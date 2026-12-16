/* Build the luma and chroma views specified by MS-RDPEGFX 3.3.8.3. */

#include "convert.h"

struct yuv {
    unsigned y, u, v;
};

/**
 * Convert one RGB pixel using the 8-bit BT.709 studio-range coefficients,
 * those of each chroma rounded to sum to 0, so that grey has no colour and
 * grey text leaves AVC444's chroma view as it was.
 */
static struct yuv pixel(const uint8_t *p, unsigned red)
{
    int r = p[red], g = p[1], b = p[2 - red];
    struct yuv color;

    color.y = (16 * 256 + 47 * r + 157 * g + 16 * b + 128) / 256;
    color.u = (128 * 256 - 26 * r - 86 * g + 112 * b + 128) / 256;
    color.v = (128 * 256 + 112 * r - 102 * g - 10 * b + 128) / 256;
    return color;
}

/** Store the three chroma samples not recoverable from the main view alone. */
static void pack_chroma(const struct rdp_nv12 *aux, enum rdp_codec codec, unsigned width,
                        unsigned x, unsigned y, const struct yuv *b, const struct yuv *c,
                        const struct yuv *d)
{
    uint8_t *uv = aux->uv + (size_t)(y / 2) * aux->uv_stride;

    if (codec == RDP_CODEC_AVC444V2) {
        uint8_t *top = aux->y + (size_t)y * aux->y_stride + x / 2;
        uint8_t *bottom = top + aux->y_stride;
        unsigned i = 2 * (x / 4) + (x % 4) / 2;

        top[0] = b->u;
        top[width / 2] = b->v;
        bottom[0] = d->u;
        bottom[width / 2] = d->v;
        uv[i] = c->u;
        uv[i + width / 2] = c->v;
    } else {
        unsigned row = (y / 16) * 16 + (y % 16) / 2;
        uint8_t *u = aux->y + (size_t)row * aux->y_stride + x;
        uint8_t *v = u + (size_t)8 * aux->y_stride;

        u[0] = c->u;
        u[1] = d->u;
        v[0] = c->v;
        v[1] = d->v;
        uv[x] = b->u;
        uv[x + 1] = b->v;
    }
}

/** Convert pairs of rows, reusing the same samples in both views. */
void rdp_pack_nv12(const struct rdp_frame *f, enum rdp_codec codec, unsigned width,
                   unsigned height, const struct rdp_nv12 *main, const struct rdp_nv12 *aux)
{
    unsigned x, y, red = f->format == RDP_FORMAT_XBGR8888 ? 0 : 2;

    for (y = 0; y < height; y += 2) {
        unsigned sy0 = y < f->height ? y : f->height - 1;
        unsigned sy1 = y + 1 < f->height ? y + 1 : f->height - 1;
        const uint8_t *top = f->data + (size_t)sy0 * f->stride;
        const uint8_t *bottom = f->data + (size_t)sy1 * f->stride;
        uint8_t *ly0 = main->y + (size_t)y * main->y_stride;
        uint8_t *ly1 = ly0 + main->y_stride;
        uint8_t *uv = main->uv + (size_t)(y / 2) * main->uv_stride;

        for (x = 0; x < width; x += 2) {
            unsigned sx0 = x < f->width ? x : f->width - 1;
            unsigned sx1 = x + 1 < f->width ? x + 1 : f->width - 1;
            struct yuv a = pixel(top + (size_t)sx0 * 4, red);
            struct yuv b = pixel(top + (size_t)sx1 * 4, red);
            struct yuv c = pixel(bottom + (size_t)sx0 * 4, red);
            struct yuv d = pixel(bottom + (size_t)sx1 * 4, red);

            ly0[x] = a.y;
            ly0[x + 1] = b.y;
            ly1[x] = c.y;
            ly1[x + 1] = d.y;
            uv[x] = (a.u + b.u + c.u + d.u + 2) / 4;
            uv[x + 1] = (a.v + b.v + c.v + d.v + 2) / 4;
            if (aux)
                pack_chroma(aux, codec, width, x, y, &b, &c, &d);
        }
    }
}
