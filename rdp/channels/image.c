/*
 * image.c: pictures on the clipboard, between the device-independent bitmap
 * that Windows has and the PNG file that the desktop's programs have.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "conn.h"

#ifdef RDP_HAVE_PNG
#include <png.h>

/* A picture of more pixels than an 8K screen is refused. */
#define MAX_PIXELS (8192u * 8192u)

#define COMPRESSION_RGB       0
#define COMPRESSION_BITFIELDS 3

/** What a bitmap's header says. */
struct dib {
    uint32_t width, height;
    int top_down;
    uint32_t bits;
    uint32_t mask[4]; /* of red, green, blue and alpha, for 16 and 32 bits */
    const uint8_t *palette;
    uint32_t colors;
    const uint8_t *pixels;
    size_t stride;
};

/** The little-endian number at `p`. */
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** Store a little-endian number. */
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** Find the masks, which follow the first header and are part of the later
 * ones. Returns the bytes they take after the header, or -1. */
static int read_masks(struct dib *d, const uint8_t *p, size_t len, uint32_t header,
                      uint32_t compression)
{
    uint32_t n = header >= 56 ? 4 : 3, i;

    if (d->bits == 16) {
        d->mask[0] = 0x7c00;
        d->mask[1] = 0x03e0;
        d->mask[2] = 0x001f;
    } else {
        d->mask[0] = 0xff0000;
        d->mask[1] = 0x00ff00;
        d->mask[2] = 0x0000ff;
        d->mask[3] = d->bits == 32 ? 0xff000000u : 0;
    }
    if (compression != COMPRESSION_BITFIELDS)
        return 0;
    if (len < 40 + n * 4)
        return -1;
    d->mask[3] = 0;
    for (i = 0; i < n; i++)
        d->mask[i] = get32(p + 40 + i * 4);
    return header == 40 ? 12 : 0;
}

/** Read a bitmap's header and check that its pixels are there. Returns 0 or -1. */
static int read_dib(struct dib *d, const uint8_t *p, size_t len)
{
    uint32_t header, compression;
    size_t at;
    int32_t h;
    int masks;

    memset(d, 0, sizeof(*d));
    if (len < 40)
        return -1;
    header = get32(p);
    if (header < 40 || header > 1024 || header > len)
        return -1;
    d->width = get32(p + 4);
    h = (int32_t)get32(p + 8);
    d->top_down = h < 0;
    d->height = h < 0 ? 0u - (uint32_t)h : (uint32_t)h;
    d->bits = get32(p + 12) >> 16;
    compression = get32(p + 16);
    d->colors = get32(p + 32);
    if (!d->width || !d->height || d->width > 65535 || d->height > 65535 ||
        (uint64_t)d->width * d->height > MAX_PIXELS)
        return -1;
    if (compression != COMPRESSION_RGB &&
        (compression != COMPRESSION_BITFIELDS || (d->bits != 16 && d->bits != 32)))
        return -1;
    masks = read_masks(d, p, len, header, compression);
    if (masks < 0)
        return -1;
    at = header + (size_t)masks;
    if (d->bits <= 8) {
        if (d->bits != 1 && d->bits != 4 && d->bits != 8)
            return -1;
        if (!d->colors || d->colors > 1u << d->bits)
            d->colors = 1u << d->bits;
        d->palette = p + at;
    } else if (d->bits != 16 && d->bits != 24 && d->bits != 32) {
        return -1;
    } else if (d->colors > 256) {
        return -1;
    }
    at += (size_t)d->colors * 4;
    d->stride = ((size_t)d->width * d->bits + 31) / 32 * 4;
    if (at > len || (len - at) / d->stride < d->height)
        return -1;
    d->pixels = p + at;
    return 0;
}

/** The part of `v` under `mask`, as a byte. */
static uint8_t channel(uint32_t v, uint32_t mask)
{
    uint32_t max;

    if (!mask)
        return 0;
    max = mask / (mask & -mask);
    return (uint8_t)((uint64_t)((v & mask) / (mask & -mask)) * 255 / max);
}

/** Turn a row into red, green, blue and alpha. Returns all its alphas, or'ed. */
static uint8_t read_row(const struct dib *d, const uint8_t *in, uint8_t *out)
{
    uint8_t alpha = 0;
    uint32_t x;

    for (x = 0; x < d->width; x++, out += 4) {
        uint32_t v;

        if (d->bits <= 8) {
            static const uint8_t black[4];
            uint32_t per = 8 / d->bits;
            const uint8_t *c;

            v = in[x / per] >> (8 - d->bits * (x % per + 1)) & ((1u << d->bits) - 1);
            c = v < d->colors ? d->palette + (size_t)v * 4 : black;
            out[0] = c[2];
            out[1] = c[1];
            out[2] = c[0];
            out[3] = 0;
            continue;
        }
        if (d->bits == 16)
            v = (uint32_t)in[x * 2] | (uint32_t)in[x * 2 + 1] << 8;
        else if (d->bits == 24)
            v = in[x * 3] | (uint32_t)in[x * 3 + 1] << 8 | (uint32_t)in[x * 3 + 2] << 16;
        else
            v = get32(in + (size_t)x * 4);
        out[0] = channel(v, d->mask[0]);
        out[1] = channel(v, d->mask[1]);
        out[2] = channel(v, d->mask[2]);
        out[3] = channel(v, d->mask[3]);
        alpha |= out[3];
    }
    return alpha;
}

int image_available(void)
{
    return 1;
}

/**
 * Write a bitmap as a PNG file, which the caller frees. One whose alpha is 0
 * everywhere has none, as programs that know only three colours leave it.
 * Returns 0 or -errno.
 */
int image_dib_to_png(const void *dib, size_t len, uint8_t **png, size_t *png_len)
{
    struct dib d;
    png_image image;
    uint8_t *rgba, alpha = 0;
    png_alloc_size_t size;
    size_t i, n;
    uint32_t y;
    int err = -EINVAL;

    if (read_dib(&d, dib, len) < 0)
        return -EINVAL;
    n = (size_t)d.width * d.height * 4;
    rgba = malloc(n);
    if (!rgba)
        return -ENOMEM;
    for (y = 0; y < d.height; y++)
        alpha |= read_row(&d, d.pixels + (size_t)(d.top_down ? y : d.height - 1 - y) * d.stride,
                          rgba + (size_t)y * d.width * 4);
    if (!alpha)
        for (i = 3; i < n; i += 4)
            rgba[i] = 255;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    image.width = d.width;
    image.height = d.height;
    image.format = PNG_FORMAT_RGBA;
    image.flags = PNG_IMAGE_FLAG_FAST;
    size = PNG_IMAGE_PNG_SIZE_MAX(image);
    *png = malloc(size);
    if (!*png) {
        err = -ENOMEM;
    } else if (png_image_write_to_memory(&image, *png, &size, 0, rgba, 0, NULL)) {
        *png_len = size;
        err = 0;
    } else {
        free(*png);
        *png = NULL;
    }
    png_image_free(&image);
    free(rgba);
    return err;
}

/**
 * Write a PNG file as a bitmap of 24 bits, on white where it is transparent,
 * which the caller frees. Returns 0 or -errno.
 */
int image_png_to_dib(const void *png, size_t len, uint8_t **dib, size_t *dib_len)
{
    static const png_color white = {255, 255, 255};
    png_image image;
    size_t stride, size;
    uint8_t *p = NULL;
    int err = -EINVAL;

    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, png, len))
        return -EINVAL;
    stride = ((size_t)image.width * 3 + 3) & ~(size_t)3;
    size = 40 + stride * image.height;
    if ((uint64_t)image.width * image.height > MAX_PIXELS)
        goto out;
    image.format = PNG_FORMAT_BGR;
    p = calloc(1, size);
    if (!p) {
        err = -ENOMEM;
        goto out;
    }
    put32(p, 40);
    put32(p + 4, image.width);
    put32(p + 8, image.height);
    put32(p + 12, 1 | 24u << 16);
    put32(p + 20, (uint32_t)(size - 40));
    /* A bitmap's rows go from the bottom up, which a negative stride says. */
    if (!png_image_finish_read(&image, &white, p + 40, -(png_int_32)stride, NULL))
        goto out;
    *dib = p;
    *dib_len = size;
    p = NULL;
    err = 0;
out:
    free(p);
    png_image_free(&image);
    return err;
}
#else
int image_available(void)
{
    return 0;
}

/** Report when the server was built without libpng. */
int image_dib_to_png(const void *dib, size_t len, uint8_t **png, size_t *png_len)
{
    (void)dib;
    (void)len;
    (void)png;
    (void)png_len;
    return -ENOTSUP;
}

/** The same the other way. */
int image_png_to_dib(const void *png, size_t len, uint8_t **dib, size_t *dib_len)
{
    (void)png;
    (void)len;
    (void)dib;
    (void)dib_len;
    return -ENOTSUP;
}
#endif
