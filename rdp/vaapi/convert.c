/* Build the luma and chroma views specified by MS-RDPEGFX 3.3.8.3. */

#include <string.h>

#include "convert.h"

#if defined(__i386__) || defined(__x86_64__)
#include <emmintrin.h>
#endif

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

#if defined(__i386__) || defined(__x86_64__)
/** Convert four opaque pixels to four 32-bit samples of one component. */
__attribute__((target("sse2")))
static inline __m128i component(__m128i lo, __m128i hi, __m128i coeff, unsigned bias)
{
    __m128i a = _mm_madd_epi16(lo, coeff), b = _mm_madd_epi16(hi, coeff);
    __m128i even = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), 0x88));
    __m128i odd = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), 0xdd));

    return _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(even, odd), _mm_set1_epi32(bias)), 8);
}

/** Write four luma samples; return the U and V values of the four pixels. */
__attribute__((target("sse2")))
static inline void row4(const uint8_t *rgb, uint8_t *y, __m128i yc, __m128i uc, __m128i vc,
                        __m128i *u, __m128i *v)
{
    __m128i p = _mm_loadu_si128((const __m128i *)rgb), zero = _mm_setzero_si128();
    __m128i lo = _mm_unpacklo_epi8(p, zero), hi = _mm_unpackhi_epi8(p, zero);
    __m128i luma = _mm_packs_epi32(component(lo, hi, yc, 16 * 256 + 128), zero);
    uint32_t bytes = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(luma, zero));

    memcpy(y, &bytes, sizeof(bytes));
    *u = component(lo, hi, uc, 128 * 256 + 128);
    *v = component(lo, hi, vc, 128 * 256 + 128);
}

/** Convert the interior of a pair of rows, four pixels at a time. */
__attribute__((target("sse2")))
static unsigned pack420(const uint8_t *top, const uint8_t *bottom, uint8_t *y0, uint8_t *y1,
                        uint8_t *uv, unsigned x, unsigned end, unsigned red)
{
    __m128i yc = _mm_setr_epi16(red ? 16 : 47, 157, red ? 47 : 16, 0,
                                red ? 16 : 47, 157, red ? 47 : 16, 0);
    __m128i uc = _mm_setr_epi16(red ? 112 : -26, -86, red ? -26 : 112, 0,
                                red ? 112 : -26, -86, red ? -26 : 112, 0);
    __m128i vc = _mm_setr_epi16(red ? -10 : 112, -102, red ? 112 : -10, 0,
                                red ? -10 : 112, -102, red ? 112 : -10, 0);
    __m128i two = _mm_set1_epi32(2), zero = _mm_setzero_si128();

    for (; x + 4 <= end; x += 4) {
        __m128i u0, u1, v0, v1, a, b;
        uint32_t bytes;

        row4(top + (size_t)x * 4, y0 + x, yc, uc, vc, &u0, &v0);
        row4(bottom + (size_t)x * 4, y1 + x, yc, uc, vc, &u1, &v1);
        a = _mm_add_epi32(u0, u1);
        b = _mm_add_epi32(v0, v1);
        a = _mm_srli_epi32(_mm_add_epi32(two, _mm_add_epi32(a, _mm_srli_si128(a, 4))), 2);
        b = _mm_srli_epi32(_mm_add_epi32(two, _mm_add_epi32(b, _mm_srli_si128(b, 4))), 2);
        a = _mm_shuffle_epi32(a, 0x88);
        b = _mm_shuffle_epi32(b, 0x88);
        a = _mm_packs_epi32(_mm_unpacklo_epi32(a, b), zero);
        bytes = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(a, zero));
        memcpy(uv + x, &bytes, sizeof(bytes));
    }
    return x;
}
#endif

/** Update the rectangle in both views from corresponding pairs of RGB rows. */
void rdp_pack_nv12_rect(const struct rdp_frame *f, enum rdp_codec codec, unsigned width,
                        const struct rdp_nv12 *main, const struct rdp_nv12 *aux,
                        const struct rdp_rect *rect)
{
    unsigned x, y, end = rect->x + rect->w, bottom_edge = rect->y + rect->h;
    unsigned red = f->format == RDP_FORMAT_XBGR8888 ? 0 : 2;
#if defined(__i386__) || defined(__x86_64__)
    int vector = !aux && __builtin_cpu_supports("sse2");
#endif

    for (y = rect->y; y < bottom_edge; y += 2) {
        unsigned sy0 = y < f->height ? y : f->height - 1;
        unsigned sy1 = y + 1 < f->height ? y + 1 : f->height - 1;
        const uint8_t *top = f->data + (size_t)sy0 * f->stride;
        const uint8_t *bottom = f->data + (size_t)sy1 * f->stride;
        uint8_t *ly0 = main->y + (size_t)y * main->y_stride;
        uint8_t *ly1 = ly0 + main->y_stride;
        uint8_t *uv = main->uv + (size_t)(y / 2) * main->uv_stride;

        x = rect->x;
#if defined(__i386__) || defined(__x86_64__)
        if (vector)
            x = pack420(top, bottom, ly0, ly1, uv, x, end < f->width ? end : f->width, red);
#endif
        for (; x < end; x += 2) {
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

/** Convert the whole padded picture. */
void rdp_pack_nv12(const struct rdp_frame *f, enum rdp_codec codec, unsigned width,
                   unsigned height, const struct rdp_nv12 *main, const struct rdp_nv12 *aux)
{
    struct rdp_rect rect = {0, 0, width, height};

    rdp_pack_nv12_rect(f, codec, width, main, aux, &rect);
}

/** Expand damage to chroma pairs, extending any changed edge into padding. */
void rdp_nv12_damage(struct rdp_damage *d, const struct rdp_frame *f, unsigned width,
                     unsigned height)
{
    int i;

    if (f->flags & (RDP_FRAME_FULL | RDP_FRAME_RESIZE)) {
        rdp_damage_full(d);
        return;
    }
    for (i = 0; i < f->ndamage; i++) {
        struct rdp_rect r = f->damage[i];
        unsigned right = r.x + r.w, bottom = r.y + r.h;

        r.x &= ~1;
        r.y &= ~1;
        r.w = (right == f->width ? width : (right + 1) & ~1u) - r.x;
        r.h = (bottom == f->height ? height : (bottom + 1) & ~1u) - r.y;
        rdp_damage_add(d, r, width, height);
    }
}
