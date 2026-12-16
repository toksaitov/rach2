/* Check AVC delivery, padding, colour, and fallback with one H.264 decoder. */

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>

#include "capture.h"
#include "convert.h"

#define WIDTH  66
#define HEIGHT 34
#define PAD_W  80
#define PAD_H  48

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

/** Check the order, dimensions and picture type on one decoder. */
static void decode(AVCodecContext *decoder, const struct rdp_encoded *encoded, int key)
{
    AVFrame *f = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    int i;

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
        assert(f->width == (encoded->nstreams == 1 ? WIDTH : PAD_W));
        assert(f->height == (encoded->nstreams == 1 ? HEIGHT : PAD_H));
        if (i == 0) {
            assert(f->color_range == AVCOL_RANGE_MPEG);
            assert(f->colorspace == AVCOL_SPC_BT709);
            assert((!!(f->flags & AV_FRAME_FLAG_KEY)) == key);
            check_color(f);
        }
        av_frame_unref(f);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    av_frame_free(&f);
}

/** Check the v2 chroma at unequal coordinates and the padded edge. */
static void chroma(const struct rdp_frame *source)
{
    uint8_t ay[PAD_W * PAD_H], auv[PAD_W * PAD_H / 2];
    uint8_t by[PAD_W * PAD_H], buv[PAD_W * PAD_H / 2];
    struct rdp_nv12 a = {ay, auv, PAD_W, PAD_W}, b = {by, buv, PAD_W, PAD_W};

    rdp_pack_nv12(source, RDP_CODEC_AVC444V2, PAD_W, PAD_H, &a, &b);
    assert(ay[4 * PAD_W + 8] == 63 && ay[4 * PAD_W + 49] == 32);
    assert(by[4 * PAD_W + 4] == 102 && by[4 * PAD_W + PAD_W / 2 + 4] == 240);
    assert(by[4 * PAD_W + 24] == 240 && by[4 * PAD_W + PAD_W / 2 + 24] == 118);
    assert(buv[2 * PAD_W + 4] == 102 && buv[2 * PAD_W + 5] == 102);
    assert(buv[2 * PAD_W + PAD_W / 2 + 4] == 240 && buv[2 * PAD_W + PAD_W / 2 + 5] == 240);
    assert(ay[(PAD_H - 1) * PAD_W + WIDTH - 1] == 16 && ay[PAD_W * PAD_H - 1] == 16);
}

/** Refuse GPU paths with no render node, then open and exercise software. */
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
        assert(encoded.lc == 0 && encoded.nstreams == (codec == RDP_CODEC_AVC420 ? 1 : 2));
        decode(decoder, &encoded, i == 0);
    }
    bad.stride = 1;
    assert(encoder->ops->encode(encoder, &bad, 0, &encoded) == -EINVAL);
    assert(encoder->ops->encode(encoder, source, 0, &encoded) == 0 && encoded.keyframe);
    decode(decoder, &encoded, 1);
    assert(encoder->ops->set_rate(encoder, 1000000, 24) == 0);
    assert(encoder->ops->encode(encoder, source, 0, &encoded) == 0 && encoded.keyframe);
    decode(decoder, &encoded, 1);
    assert(encoder->ops->encode(encoder, source, RDP_ENCODE_KEYFRAME, &encoded) == 0 &&
           encoded.keyframe);
    decode(decoder, &encoded, 1);
    encoder->ops->close(encoder);
    avcodec_free_context(&decoder);
}

/** Check conversion, both layouts, and fallback after rejected input. */
int main(void)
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

    assert(setenv("RDP_RENDER_NODE", "/dev/null/rdp-unavailable", 1) == 0);
    av_log_set_level(AV_LOG_QUIET);
    paint(pixels);
    chroma(&source);
    check_encoder(RDP_CODEC_AVC420, &source, 30);
    check_encoder(RDP_CODEC_AVC444, &source, 30);
    check_encoder(RDP_CODEC_AVC444V2, &source, 60);
    puts("rdp-graphics: encoder: pass");
    return 0;
}
