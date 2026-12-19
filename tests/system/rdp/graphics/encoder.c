/* Check AVC delivery, padding, colour, fallback, refinement and a change of
 * rate, with one H.264 decoder, and the quantizers a VA path chooses. */

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>

#include "capture.h"
#include "convert.h"
#include "headers.h"
#include "qprate.h"

#define WIDTH   66
#define HEIGHT  34
/* Coded size: whole macroblocks, and for AVC444v2 a width that
 * is a multiple of 32, at half of which its chroma view's V samples start. */
#define PAD_W   80
#define PAD_W_2 96
#define PAD_H   48

/* The page of text that refinement sharpens: its size; the rate it is coded
 * at, a twelfth of 3 Mbit/s for a twelfth of 1280x720, which leaves a new
 * page coarse; and the passes that may take to be sharp, 19 for AVC420 and
 * 22 for AVC444 with libx264 of 2025. */
#define PAGE_W      320
#define PAGE_H      240
#define PAGE_RATE   250000
#define PAGE_FPS    30
#define PAGE_PASSES 32

/** Compare whole and partial conversions in both RGB byte orders. */
static void check_damage(void)
{
    enum { W = 65, H = 33, PW = PAD_W_2 + 8, PH = PAD_H, SIZE = PW * PH * 3 / 2 };
    static const struct rdp_rect changes[] = {
        {3, 5, 17, 3}, {64, 32, 1, 1}, {0, 31, 5, 2}, {63, 0, 2, 5}};
    uint8_t pixels[H][W * 4 + 8];
    uint8_t current[2][SIZE], whole[2][SIZE], scalar[SIZE];
    struct rdp_nv12 live[2] = {{current[0], current[0] + PW * PH, PW, PW},
                               {current[1], current[1] + PW * PH, PW, PW}};
    struct rdp_nv12 ref[2] = {{whole[0], whole[0] + PW * PH, PW, PW},
                              {whole[1], whole[1] + PW * PH, PW, PW}};
    struct rdp_nv12 scalar_main = {scalar, scalar + PW * PH, PW, PW};
    struct rdp_frame f = {
        .data = &pixels[0][0], .stride = sizeof(pixels[0]), .width = W, .height = H};
    uint32_t rng = 1234567;
    unsigned layout, codec, step, x, y;

    for (layout = 0; layout < 2; layout++) {
        f.format = layout ? RDP_FORMAT_XBGR8888 : RDP_FORMAT_XRGB8888;
        for (codec = RDP_CODEC_AVC420; codec <= RDP_CODEC_AVC444V2; codec++) {
            unsigned width = codec == RDP_CODEC_AVC444V2 ? PAD_W_2 : PAD_W;
            struct rdp_nv12 *live_aux = codec == RDP_CODEC_AVC420 ? NULL : &live[1];
            struct rdp_nv12 *ref_aux = codec == RDP_CODEC_AVC420 ? NULL : &ref[1];

            memset(current, 0x6b, sizeof(current));
            memset(whole, 0x6b, sizeof(whole));
            memset(scalar, 0x6b, sizeof(scalar));
            for (y = 0; y < H; y++)
                for (x = 0; x < sizeof(pixels[0]); x++) {
                    rng = rng * 1664525u + 1013904223u;
                    pixels[y][x] = rng >> 24;
                }
            rdp_pack_nv12(&f, codec, width, PH, &live[0], live_aux);
            for (step = 0; step < sizeof(changes) / sizeof(changes[0]); step += 2) {
                struct rdp_damage d = {0};
                unsigned i;

                f.ndamage = 2;
                for (i = 0; i < 2; i++) {
                    struct rdp_rect r = changes[step + i];

                    f.damage[i] = r;
                    for (y = r.y; y < (unsigned)(r.y + r.h); y++)
                        for (x = 4 * r.x; x < (unsigned)(4 * (r.x + r.w)); x++)
                            pixels[y][x] ^= 0xff;
                }
                rdp_nv12_damage(&d, &f, width, PH);
                for (i = 0; i < (unsigned)d.n; i++)
                    rdp_pack_nv12_rect(&f, codec, width, &live[0], live_aux, &d.rect[i]);
                rdp_pack_nv12(&f, codec, width, PH, &ref[0], ref_aux);
                assert(memcmp(current, whole, sizeof(current)) == 0);
                if (codec == RDP_CODEC_AVC420) {
                    rdp_pack_nv12(&f, RDP_CODEC_AVC444, width, PH, &scalar_main, &ref[1]);
                    assert(memcmp(current[0], scalar, sizeof(scalar)) == 0);
                    memset(whole[1], 0x6b, sizeof(whole[1]));
                }
            }
        }
    }
}

/** Check both header windows, their start codes and a truncated packet. */
static void check_headers(void)
{
    static const uint8_t sps[] = {0, 0, 0, 1, 0x67};
    static const uint8_t pps[] = {0, 0, 0, 1, 0x68};
    static const uint8_t idr[] = {0, 0, 0, 1, 0x65};
    uint8_t packet[43 + 30 + sizeof(idr)];

    memset(packet, 0x80, sizeof(packet));
    memcpy(packet, sps, sizeof(sps));
    memcpy(packet + 43, pps, sizeof(pps));
    memcpy(packet + 43 + 29, idr, sizeof(idr));
    assert(strcmp(rdp_h264_header_error(packet, 43 + 29 + sizeof(idr)),
                  "h.264 sps exceeds 39 bytes") == 0);
    assert(rdp_h264_header_error(packet, 0));

    memset(packet + 39, 0x80, sizeof(packet) - 39);
    memcpy(packet + 39, pps, sizeof(pps));
    memcpy(packet + 39 + 30, idr, sizeof(idr));
    assert(strcmp(rdp_h264_header_error(packet, 39 + 30 + sizeof(idr)),
                  "h.264 pps exceeds 29 bytes") == 0);
    assert(rdp_h264_header_error(packet, 39 + 30 + sizeof(idr) - 1));
    memcpy(packet + 39 + 29, idr, sizeof(idr));
    assert(!rdp_h264_header_error(packet, 39 + 29 + sizeof(idr)));
    memcpy(packet + 39 + 29, idr + 1, sizeof(idr) - 1);
    assert(!rdp_h264_header_error(packet, 39 + 29 + sizeof(idr) - 1));
    assert(rdp_h264_header_error(packet + 1, 39 + 29 + sizeof(idr) - 2));
    packet[39] = 0x80;
    assert(rdp_h264_header_error(packet, 39 + 29 + sizeof(idr) - 1));
}

/** Paint separate red and blue fields and a dark bottom edge. */
static void paint(uint8_t *pixels)
{
    unsigned x, y;

    for (y = 0; y < HEIGHT; y++)
        for (x = 0; x < WIDTH; x++) {
            uint8_t *p = pixels + (y * WIDTH + x) * 4;

            p[0] = y < HEIGHT - 2 && x >= WIDTH / 2 ? 255 : 0;
            p[1] = 0;
            p[2] = y < HEIGHT - 2 && x < WIDTH / 2 ? 255 : 0;
        }
}

/** Compare the streams through a dropped picture and a codec restart. */
static void check_incremental(void)
{
    const struct rdp_encoder_ops *ops = rdp_encoder_find("software");
    struct rdp_encoder_config config = {.codec = RDP_CODEC_AVC420,
                                        .kind = RDP_FRAME_MEMORY,
                                        .width = WIDTH,
                                        .height = HEIGHT,
                                        .format = RDP_FORMAT_XRGB8888,
                                        .fps = 30,
                                        .qp = 22};
    uint8_t pixels[WIDTH * HEIGHT * 4] = {0};
    struct rdp_frame f = {.width = WIDTH,
                          .height = HEIGHT,
                          .stride = WIDTH * 4,
                          .data = pixels,
                          .kind = RDP_FRAME_MEMORY,
                          .format = RDP_FORMAT_XRGB8888,
                          .fence_fd = -1};
    struct rdp_encoder *incremental, *whole;
    unsigned step;

    assert(ops && !ops->open(&config, &incremental) && !ops->open(&config, &whole));
    for (step = 1; step <= 7; step++) {
        struct rdp_encoded a, b;
        unsigned x = 5 * step, y = HEIGHT - 1;

        memset(pixels + (y * WIDTH + x) * 4, 127 + step, 4);
        f.seq = step;
        f.ndamage = 1;
        f.damage[0] = (struct rdp_rect){x, y, 1, 1};
        f.flags = 0;
        if (step == 3)
            continue;
        if (step == 5) {
            f.width--;
            assert(ops->encode(incremental, &f, 0, &a) == -EINVAL);
            assert(ops->encode(whole, &f, 0, &b) == -EINVAL);
            f.width++;
            continue;
        }
        assert(!ops->encode(incremental, &f, 0, &a));
        f.flags = RDP_FRAME_FULL;
        f.ndamage = 0;
        assert(!ops->encode(whole, &f, 0, &b));
        assert(a.nstreams == 1 && b.nstreams == 1 && a.keyframe == (step == 1 || step == 6));
        assert(a.stream[0].size == b.stream[0].size);
        assert(memcmp(a.stream[0].data, b.stream[0].data, a.stream[0].size) == 0);
    }
    ops->close(incremental);
    ops->close(whole);
}

/** Check a decoded pixel near the centre of each saturated colour. */
static void check_color(const AVFrame *f)
{
    int red_y = f->data[0][f->linesize[0] * 9 + 8];
    int blue_y = f->data[0][f->linesize[0] * 9 + 48];
    int red_u = f->data[1][f->linesize[1] * 4 + 4];
    int blue_u = f->data[1][f->linesize[1] * 4 + 24];
    int red_v = f->data[2][f->linesize[2] * 4 + 4];
    int blue_v = f->data[2][f->linesize[2] * 4 + 24];

    assert(abs(red_y - 63) <= 3 && abs(blue_y - 32) <= 3);
    assert(abs(red_u - 102) <= 3 && abs(blue_u - 240) <= 3);
    assert(abs(red_v - 240) <= 3 && abs(blue_v - 118) <= 3);
}

/**
 * Check a decoded AVC444v2 chroma view: the U samples of each field from
 * its left edge, and their V samples from half of its width.
 */
static void check_chroma_v2(const AVFrame *f)
{
    const uint8_t *row = f->data[0] + f->linesize[0] * 4;

    assert(abs(row[4] - 102) <= 4 && abs(row[24] - 240) <= 4);
    assert(abs(row[PAD_W_2 / 2 + 4] - 240) <= 4 && abs(row[PAD_W_2 / 2 + 24] - 118) <= 4);
}

/**
 * Check the order, dimensions and picture type on one decoder, the colour
 * of the luma view and, for AVC444v2, the layout of the chroma view.
 */
static void decode(AVCodecContext *decoder, enum rdp_codec codec, const struct rdp_encoded *encoded,
                   int key)
{
    AVFrame *f = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    int i, pad_w = codec == RDP_CODEC_AVC444V2 ? PAD_W_2 : PAD_W;

    assert(f && packet);
    for (i = 0; i < encoded->nstreams; i++) {
        const struct rdp_bitstream *stream = &encoded->stream[i];

        assert(stream->size > 4 && stream->size < INT32_MAX);
        assert(stream->data[0] == 0 && stream->data[1] == 0 &&
               (stream->data[2] == 1 || (stream->data[2] == 0 && stream->data[3] == 1)));
        assert(av_new_packet(packet, (int)stream->size) == 0);
        memcpy(packet->data, stream->data, stream->size);
        assert(avcodec_send_packet(decoder, packet) == 0);
        assert(avcodec_receive_frame(decoder, f) == 0);
        assert(f->pict_type != AV_PICTURE_TYPE_B);
        assert(f->width == pad_w);
        assert(f->height == PAD_H);
        if (i == 0 && encoded->lc != 2) {
            assert(f->color_range == AVCOL_RANGE_MPEG);
            assert(f->colorspace == AVCOL_SPC_BT709);
            assert((!!(f->flags & AV_FRAME_FLAG_KEY)) == key);
            check_color(f);
        } else if (codec == RDP_CODEC_AVC444V2) {
            check_chroma_v2(f);
        }
        av_frame_unref(f);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    av_frame_free(&f);
}

/**
 * Check the v2 chroma at unequal coordinates, with its V samples from half
 * of the width rounded up to 32, and the padded edge.
 */
static void chroma(const struct rdp_frame *source)
{
    enum { W = PAD_W_2 };
    uint8_t ay[W * PAD_H], auv[W * PAD_H / 2];
    uint8_t by[W * PAD_H], buv[W * PAD_H / 2];
    struct rdp_nv12 a = {ay, auv, W, W}, b = {by, buv, W, W};

    rdp_pack_nv12(source, RDP_CODEC_AVC444V2, W, PAD_H, &a, &b);
    assert(ay[4 * W + 8] == 63 && ay[4 * W + 49] == 32);
    assert(by[4 * W + 4] == 102 && by[4 * W + W / 2 + 4] == 240);
    assert(by[4 * W + 24] == 240 && by[4 * W + W / 2 + 24] == 118);
    assert(buv[2 * W + 4] == 102 && buv[2 * W + 5] == 102);
    assert(buv[2 * W + W / 2 + 4] == 240 && buv[2 * W + W / 2 + 5] == 240);
    assert(ay[(PAD_H - 1) * W + WIDTH - 1] == 16 && ay[W * PAD_H - 1] == 16);
}

/**
 * Refuse GPU paths with no render node, then open and exercise software:
 * a frame like the last codes one view, the one coded last.
 */
static void check_encoder(enum rdp_codec codec, const struct rdp_frame *source, unsigned fps)
{
    struct rdp_encoder_config config = {
        codec, RDP_FRAME_MEMORY, WIDTH, HEIGHT, RDP_FORMAT_XRGB8888, fps, 0, 17};
    const struct rdp_encoder_ops *const *ops;
    struct rdp_encoder *encoder = NULL;
    AVCodecContext *decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    struct rdp_encoded encoded;
    struct rdp_frame bad = *source;
    unsigned i;

    assert(decoder);
    decoder->thread_count = 1;
    assert(avcodec_open2(decoder, NULL, NULL) == 0);
    for (ops = rdp_encoders; *ops; ops++) {
        int rc = (*ops)->open(&config, &encoder);

        if (!rc)
            break;
        assert(rc == -ENOTSUP);
    }
    assert(encoder && strcmp(encoder->ops->name, "software") == 0);
    for (i = 0; i < 3; i++) {
        assert(encoder->ops->encode(encoder, source, 0, &encoded) == 0);
        assert(encoded.keyframe == (i == 0));
        if (codec == RDP_CODEC_AVC420)
            assert(encoded.lc == 0 && encoded.nstreams == 1);
        else
            assert(i == 0 ? encoded.lc == 0 && encoded.nstreams == 2
                          : encoded.lc == 2 && encoded.nstreams == 1);
        decode(decoder, codec, &encoded, i == 0);
    }
    bad.stride = 1;
    assert(encoder->ops->encode(encoder, &bad, 0, &encoded) == -EINVAL);
    assert(encoder->ops->encode(encoder, source, 0, &encoded) == 0 && encoded.keyframe);
    decode(decoder, codec, &encoded, 1);
    assert(encoder->ops->set_rate(encoder, 1000000, 24) == 0);
    assert(encoder->ops->encode(encoder, source, 0, &encoded) == 0 && encoded.keyframe);
    decode(decoder, codec, &encoded, 1);
    assert(encoder->ops->encode(encoder, source, RDP_ENCODE_KEYFRAME, &encoded) == 0 &&
           encoded.keyframe);
    decode(decoder, codec, &encoded, 1);
    encoder->ops->close(encoder);
    avcodec_free_context(&decoder);
}

/**
 * Draw ragged lines of words, letters of strokes a pixel wide, dark on light,
 * from `seed`.
 */
static void page(uint8_t *pixels, unsigned seed)
{
    unsigned x, y, k, i, end;

    memset(pixels, 235, PAGE_W * PAGE_H * 4);
    srand(seed);
    for (y = 2; y + 16 <= PAGE_H; y += 20)
        for (x = 2, end = PAGE_W / 2 + rand() % (PAGE_W / 2); x + 8 <= end; x += 9) {
            if (rand() % 6 == 0)
                continue;
            for (k = 0; k < 3; k++) {
                unsigned vertical = rand() & 1, a = rand() % 7, b = 2 + rand() % 12;

                for (i = 0; i < (vertical ? 9u : 5u); i++) {
                    unsigned px = x + a + (vertical ? 0 : i), py = y + b + (vertical ? i : 0);

                    if (px < x + 8 && py < y + 16)
                        memset(pixels + (py * PAGE_W + px) * 4, 16, 3);
                }
            }
        }
}

/**
 * Decode a frame's pictures and return the luma view's distance from
 * `want`, as PSNR, or -1 when the frame has no luma view.
 */
static double distance(AVCodecContext *decoder, const struct rdp_encoded *encoded,
                       const uint8_t *want)
{
    AVFrame *f = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    double psnr = -1;
    unsigned x, y;
    int i;

    assert(f && packet && encoded->nstreams >= 1);
    for (i = 0; i < encoded->nstreams; i++) {
        double sum = 0;

        assert(av_new_packet(packet, (int)encoded->stream[i].size) == 0);
        memcpy(packet->data, encoded->stream[i].data, encoded->stream[i].size);
        assert(avcodec_send_packet(decoder, packet) == 0);
        assert(avcodec_receive_frame(decoder, f) == 0);
        if (i == 0 && encoded->lc != 2) {
            for (y = 0; y < PAGE_H; y++)
                for (x = 0; x < PAGE_W; x++) {
                    int d = f->data[0][y * f->linesize[0] + x] - want[y * PAGE_W + x];

                    sum += d * d;
                }
            sum /= PAGE_W * PAGE_H;
            psnr = sum > 0 ? 10 * log10(255.0 * 255.0 / sum) : 99;
        }
        av_frame_unref(f);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    av_frame_free(&f);
    return psnr;
}

/**
 * Check the size under which a coded picture is small, in bytes: at 3
 * Mbit/s and 30 frames a second a frame's share is 12,500 bytes, and an
 * eighth of it 1,562.
 */
static void check_small(void)
{
    assert(rdp_small_bytes(3000000, 30) == 1562);
    assert(rdp_small_bytes(3000000, 60) == 781);
    assert(rdp_small_bytes(3000000, 0) == 1562);
    assert(rdp_small_bytes(PAGE_RATE, PAGE_FPS) == 130);
}

/**
 * Check the quantizer that a VA path whose driver takes one for each picture
 * chooses for the rate: RDP_SHARP_QP for what fits, six steps coarser for
 * each halving of the bytes left for a change, none coarser than
 * RDP_QPRATE_MAX, and the line's backlog counted until the rate has carried
 * it. A change of 65,536 pixels coded at 30 in 8,192 bytes costs twice that
 * at RDP_SHARP_QP, 16,407 bytes by the steps of 57/64; learned again and
 * again, it is chosen again for the same bytes, and 36 for half of them.
 * What a refinement or a small change cost teaches nothing. A change a frame
 * after another has a frame's share alone, however much of half a second's
 * rate the line has left: at 1 Mbit/s and 30 frames a second 4,369 bytes,
 * which take it to 36; an IDR, or a change once RDP_QPRATE_MOTION_NS has
 * passed or after a refinement, has the rest of the half second.
 */
static void check_qprate(void)
{
    const uint64_t second = 1000000000ULL;
    struct rdp_qprate r;
    uint64_t now = second;
    int i;

    rdp_qprate_init(&r);
    assert(rdp_qprate_pick(&r, 8000000, 30, PAGE_W * PAGE_H, 1, now) == RDP_SHARP_QP);
    assert(rdp_qprate_pick(&r, 8000000, 30, 8 * 16, 0, now) == RDP_SHARP_QP);
    assert(rdp_qprate_pick(&r, 100000, 30, 8192ULL * 8192, 1, now) == RDP_QPRATE_MAX);
    for (i = 0; i < 40; i++) {
        now += 11 * second;
        rdp_qprate_coded(&r, 131072, 30, 65536, 8192, 0, now);
    }
    now += 11 * second;
    assert(rdp_qprate_pick(&r, 131072, 30, 65536, 0, now) == 30);
    assert(rdp_qprate_pick(&r, 65536, 30, 65536, 0, now) == 36);
    rdp_qprate_coded(&r, 131072, RDP_SHARP_QP, 0, 500000, 0, now);
    rdp_qprate_coded(&r, 131072, RDP_SHARP_QP, 100, 1000, 0, now);
    /* The 501,000 bytes just counted leave a frame's share, 546 bytes. */
    assert(rdp_qprate_pick(&r, 131072, 30, 65536, 0, now) == RDP_QPRATE_MAX);
    now += 40 * second;
    assert(rdp_qprate_pick(&r, 131072, 30, 65536, 0, now) == 30);
    rdp_qprate_coded(&r, 131072, 30, 65536, 8192, 0, now);
    assert(rdp_qprate_pick(&r, 131072, 30, 65536, 0, now) == RDP_QPRATE_MAX);
    assert(rdp_qprate_pick(&r, 131072, 30, 65536, 0, now + second / 2) == 30);
    now += 40 * second;
    rdp_qprate_coded(&r, 131072, 30, 65536, 8192, 0, now);
    assert(rdp_qprate_pick(&r, 1048576, 30, 65536, 0, now + second / 30) == 36);
    assert(rdp_qprate_pick(&r, 1048576, 30, 65536, 1, now + second / 30) == RDP_SHARP_QP);
    assert(rdp_qprate_pick(&r, 1048576, 30, 65536, 0, now + RDP_QPRATE_MOTION_NS) == RDP_SHARP_QP);
    rdp_qprate_coded(&r, 131072, RDP_SHARP_QP, 0, 8192, 0, now + second);
    assert(rdp_qprate_pick(&r, 1048576, 30, 65536, 0, now + second + second / 30) == RDP_SHARP_QP);
}

/**
 * Code a page of text and a new one over it, as a window opens, then the
 * new one again as refinements: the first within its share of the rate, the
 * whole picture sharp in PAGE_PASSES, its luma nearer the page than the
 * coarse one. A pass is sharp only at RDP_SHARP_QP or finer and under
 * rdp_small_bytes(), and an AVC420 pass that is both is sharp. The grey
 * page changes only AVC444's luma view, which is coded alone. Then halve
 * the rate, which libx264 takes without an IDR.
 */
static void check_refine(enum rdp_codec codec)
{
    static uint8_t pixels[PAGE_W * PAGE_H * 4], luma[PAGE_W * PAGE_H], uv[PAGE_W * PAGE_H / 2];
    static uint8_t aux_luma[PAGE_W * PAGE_H], aux_uv[PAGE_W * PAGE_H / 2];
    struct rdp_encoder_config config = {
        codec, RDP_FRAME_MEMORY, PAGE_W, PAGE_H, RDP_FORMAT_XRGB8888, PAGE_FPS, PAGE_RATE, 0};
    struct rdp_frame source = {.width = PAGE_W,
                               .height = PAGE_H,
                               .stride = PAGE_W * 4,
                               .data = pixels,
                               .kind = RDP_FRAME_MEMORY,
                               .format = RDP_FORMAT_XRGB8888,
                               .fence_fd = -1,
                               .memfd = -1};
    struct rdp_nv12 nv12 = {luma, uv, PAGE_W, PAGE_W};
    struct rdp_nv12 aux = {aux_luma, aux_uv, PAGE_W, PAGE_W};
    const struct rdp_encoder_ops *ops = rdp_encoder_find("software");
    AVCodecContext *decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    struct rdp_encoder *encoder = NULL;
    struct rdp_encoded encoded;
    double coarse = 0, now = 0, d;
    size_t most = 0, total = 0, small = rdp_small_bytes(PAGE_RATE, PAGE_FPS);
    int i, qp = -1;

    assert(ops && decoder);
    decoder->thread_count = 1;
    assert(avcodec_open2(decoder, NULL, NULL) == 0);
    assert(ops->open(&config, &encoder) == 0);
    for (i = 0; i < 2; i++) {
        page(pixels, (unsigned)i + 1);
        rdp_pack_nv12(&source, codec, PAGE_W, PAGE_H, &nv12,
                      codec == RDP_CODEC_AVC420 ? NULL : &aux);
        assert(encoder->ops->encode(encoder, &source, 0, &encoded) == 0);
        assert(encoded.keyframe == (i == 0));
        coarse = distance(decoder, &encoded, luma);
    }
    assert(encoded.lc == (codec == RDP_CODEC_AVC420 ? 0 : 1) && encoded.nstreams == 1);
    assert(encoded.qp > RDP_SHARP_QP && !encoded.sharp);
    for (i = 0; i < PAGE_PASSES && !encoded.sharp; i++) {
        assert(encoder->ops->encode(encoder, &source, RDP_ENCODE_REFINE, &encoded) == 0);
        assert(!encoded.keyframe && encoded.qp >= 0 && encoded.nstreams == 1);
        assert(i > 0 || encoded.stream[0].size <= PAGE_RATE / PAGE_FPS / 8);
        if (codec == RDP_CODEC_AVC420)
            assert(encoded.sharp == (encoded.qp <= RDP_SHARP_QP && encoded.stream[0].size < small));
        else if (encoded.sharp)
            assert(encoded.qp <= RDP_SHARP_QP && encoded.stream[0].size < small);
        most = encoded.stream[0].size > most ? encoded.stream[0].size : most;
        total += encoded.stream[0].size;
        if ((d = distance(decoder, &encoded, luma)) >= 0) {
            now = d;
            qp = encoded.qp;
        }
    }
    printf("rdp-graphics: encoder: %s refined from %.1f dB to %.1f dB, luma quantizer %d, in %d "
           "passes of %zu bytes, %zu at most\n",
           codec == RDP_CODEC_AVC420 ? "avc420" : "avc444", coarse, now, qp, i, total, most);
    fflush(stdout);
    assert(encoded.sharp && qp <= RDP_SHARP_QP && now > coarse + 6);
    assert(encoder->ops->set_rate(encoder, PAGE_RATE / 2, PAGE_FPS) == 0);
    page(pixels, 99);
    assert(encoder->ops->encode(encoder, &source, 0, &encoded) == 0 && !encoded.keyframe);
    rdp_pack_nv12(&source, codec, PAGE_W, PAGE_H, &nv12, codec == RDP_CODEC_AVC420 ? NULL : &aux);
    (void)distance(decoder, &encoded, luma);
    encoder->ops->close(encoder);
    avcodec_free_context(&decoder);
}

/**
 * On a GPU whose driver takes a quantizer for each picture, as i965 does for
 * the HD 4400, with `vaapi-upload` and AVC420: a page drawn over another at
 * 100 kbit/s comes out coarser than sharp; one refinement codes the whole
 * picture at RDP_SHARP_QP, calls it sharp and brings its luma over 6 dB
 * nearer the page; a change of rate starts no new stream; and a letter typed
 * then, at 2 Mbit/s, is coded sharp at once. The figures are printed.
 */
static void check_va(void)
{
    static uint8_t pixels[PAGE_W * PAGE_H * 4], luma[PAGE_W * PAGE_H], uv[PAGE_W * PAGE_H / 2];
    struct rdp_encoder_config config = {RDP_CODEC_AVC420,    RDP_FRAME_MEMORY, PAGE_W, PAGE_H,
                                        RDP_FORMAT_XRGB8888, PAGE_FPS,         100000, 0};
    struct rdp_frame source = {.width = PAGE_W,
                               .height = PAGE_H,
                               .stride = PAGE_W * 4,
                               .data = pixels,
                               .kind = RDP_FRAME_MEMORY,
                               .format = RDP_FORMAT_XRGB8888,
                               .fence_fd = -1,
                               .memfd = -1};
    struct rdp_nv12 nv12 = {luma, uv, PAGE_W, PAGE_W};
    const struct rdp_encoder_ops *ops = rdp_encoder_find("vaapi-upload");
    AVCodecContext *decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    struct rdp_encoder *encoder = NULL;
    struct rdp_encoded encoded;
    double coarse = 0, fine;
    size_t change, pass;
    int i, qp, rc;

    assert(ops && decoder);
    decoder->thread_count = 1;
    assert(avcodec_open2(decoder, NULL, NULL) == 0);
    rc = ops->open(&config, &encoder);
    if (rc) {
        fprintf(stderr, "rdp-graphics: vaapi: %s does not open: %s\n", ops->name, strerror(-rc));
        exit(1);
    }
    if (encoder->rate_restarts) {
        fputs("rdp-graphics: vaapi: the driver takes no quantizer for each picture\n", stderr);
        exit(1);
    }
    for (i = 0; i < 2; i++) {
        page(pixels, (unsigned)i + 1);
        rdp_pack_nv12(&source, RDP_CODEC_AVC420, PAGE_W, PAGE_H, &nv12, NULL);
        source.seq = (uint64_t)i + 1;
        source.flags = i == 0 ? RDP_FRAME_FULL : 0;
        source.ndamage = i;
        source.damage[0] = (struct rdp_rect){0, 0, PAGE_W, PAGE_H};
        assert(encoder->ops->encode(encoder, &source, 0, &encoded) == 0);
        assert(encoded.keyframe == (i == 0) && encoded.nstreams == 1);
        coarse = distance(decoder, &encoded, luma);
    }
    qp = encoded.qp;
    change = encoded.stream[0].size;
    assert(qp > RDP_SHARP_QP && !encoded.sharp);
    source.seq++;
    source.ndamage = 0;
    assert(encoder->ops->encode(encoder, &source, RDP_ENCODE_REFINE, &encoded) == 0);
    assert(!encoded.keyframe && encoded.qp == RDP_SHARP_QP && encoded.sharp);
    pass = encoded.stream[0].size;
    fine = distance(decoder, &encoded, luma);
    assert(encoder->ops->set_rate(encoder, 2000000, PAGE_FPS) == 0);
    memset(pixels + (100 * PAGE_W + 100) * 4, 16, 8 * 4);
    rdp_pack_nv12(&source, RDP_CODEC_AVC420, PAGE_W, PAGE_H, &nv12, NULL);
    source.seq++;
    source.ndamage = 1;
    source.damage[0] = (struct rdp_rect){100, 100, 8, 1};
    assert(encoder->ops->encode(encoder, &source, 0, &encoded) == 0);
    printf("rdp-graphics: vaapi: %s: a new page at quantizer %d in %zu bytes, %.1f dB; refined at "
           "%d in %zu bytes, %.1f dB; a letter at %d in %zu bytes\n",
           ops->name, qp, change, coarse, RDP_SHARP_QP, pass, fine, encoded.qp,
           encoded.stream[0].size);
    fflush(stdout);
    assert(!encoded.keyframe && encoded.qp == RDP_SHARP_QP && encoded.sharp);
    assert(fine > coarse + 6);
    (void)distance(decoder, &encoded, luma);
    encoder->ops->close(encoder);
    avcodec_free_context(&decoder);
}

/** Check headers alone, or also test conversion, recovery and refinement. */
int main(int argc, char **argv)
{
    uint8_t pixels[WIDTH * HEIGHT * 4] = {0};
    struct rdp_frame source = {.width = WIDTH,
                               .height = HEIGHT,
                               .stride = WIDTH * 4,
                               .data = pixels,
                               .kind = RDP_FRAME_MEMORY,
                               .format = RDP_FORMAT_XRGB8888,
                               .fence_fd = -1,
                               .memfd = -1};

    if (argc == 2 && strcmp(argv[1], "--damage") == 0) {
        av_log_set_level(AV_LOG_QUIET);
        check_damage();
        check_incremental();
        puts("rdp-graphics: conversion damage: pass");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--vaapi") == 0) {
        av_log_set_level(AV_LOG_QUIET);
        check_qprate();
        check_va();
        puts("rdp-graphics: vaapi: pass");
        return 0;
    }
    check_headers();
    if (argc == 2 && strcmp(argv[1], "--headers") == 0) {
        puts("rdp-graphics: headers: pass");
        return 0;
    }
    assert(argc == 1);
    check_damage();
    assert(setenv("RDP_RENDER_NODE", "/dev/null/rdp-unavailable", 1) == 0);
    av_log_set_level(AV_LOG_QUIET);
    check_incremental();
    paint(pixels);
    chroma(&source);
    check_small();
    check_qprate();
    check_encoder(RDP_CODEC_AVC420, &source, 30);
    check_encoder(RDP_CODEC_AVC444, &source, 30);
    check_encoder(RDP_CODEC_AVC444V2, &source, 60);
    check_refine(RDP_CODEC_AVC420);
    check_refine(RDP_CODEC_AVC444);
    puts("rdp-graphics: encoder: pass");
    return 0;
}
