/*
 * picture.c: reading the pictures of a remote desktop: markers, changes and
 * structural similarity.
 */

#include "picture.h"

#include <stdlib.h>

/* Brightness that differs by this much or less is the codec's noise. */
#define NOISE 24

/* The least spread of brightness between a marker's dark and light cells. */
#define MARKER_CONTRAST 64

/* The variance of brightness above which a block holds ink. */
#define INK 100.0

uint32_t marker_bits(unsigned value)
{
    unsigned crc = 0;
    int i;

    /* CRC-8, polynomial 0x07, over the number's two bytes. */
    for (i = 15; i >= 0; i--) {
        unsigned top = (crc >> 7) ^ ((value >> i) & 1u);

        crc = (crc << 1) & 0xFFu;
        if (top)
            crc ^= 0x07u;
    }
    return (MARKER_GUARD << 24) | ((value & 0xFFFFu) << 8) | crc;
}

int clip_ahead(int from, int to)
{
    int ahead = ((to - from) % CLIP_FRAMES + CLIP_FRAMES) % CLIP_FRAMES;

    return ahead > CLIP_FRAMES / 2 ? -1 : ahead;
}

/** The mean of the 3 by 3 pixels around a point. */
static int sample(const struct plane *p, int x, int y)
{
    const uint8_t *row = p->data + (size_t)(y - 1) * (size_t)p->stride + x - 1;
    int sum = 0;
    int i;

    for (i = 0; i < 3; i++, row += p->stride)
        sum += row[0] + row[1] + row[2];
    return sum / 9;
}

/**
 * Nonzero when every cell is one shade through: the four points around each
 * cell's middle fall on the side of `level` that the middle does. It tells a
 * marker from text, and from a marker whose cells have another width.
 */
static int marker_solid(const struct plane *p, int x, int y, int cell, uint32_t bits, int level)
{
    int i;
    int k;

    for (i = 0; i < MARKER_CELLS; i++) {
        int dark = (int)(bits >> (MARKER_CELLS - 1 - i) & 1u);

        for (k = 0; k < 4; k++) {
            int px = x + cell * i + (k & 1 ? cell * 3 / 4 : cell / 4);
            int py = y + (k & 2 ? cell * 3 / 2 : cell / 2);

            if ((sample(p, px, py) < level) != dark)
                return 0;
        }
    }
    return 1;
}

/**
 * Read a marker whose corner is about (x, y), within a quarter of a cell.
 * Returns its number or -1.
 */
static int marker_read(const struct plane *p, int x, int y, int cell)
{
    int v[MARKER_CELLS];
    int low = 255;
    int high = 0;
    int cy = y + cell * MARKER_TALL / 2;
    uint32_t bits = 0;
    int i;

    if (x < 0 || y < 1 || x + cell * MARKER_CELLS > p->w || y + cell * MARKER_TALL >= p->h)
        return -1;
    /* The guard begins 1110, dark three times and then light; most places
     * fail here. */
    v[0] = sample(p, x + cell / 2, cy);
    v[3] = sample(p, x + cell * 3 + cell / 2, cy);
    if (v[3] - v[0] < MARKER_CONTRAST)
        return -1;
    for (i = 0; i < MARKER_CELLS; i++) {
        v[i] = sample(p, x + cell * i + cell / 2, cy);
        low = v[i] < low ? v[i] : low;
        high = v[i] > high ? v[i] : high;
    }
    for (i = 0; i < MARKER_CELLS; i++)
        bits = (bits << 1) | (v[i] < (low + high) / 2);
    if (marker_bits((bits >> 8) & 0xFFFFu) != bits ||
        !marker_solid(p, x, y, cell, bits, (low + high) / 2))
        return -1;
    return (int)((bits >> 8) & 0xFFFFu);
}

/**
 * Move a marker's corner from about right to exact: where its first cell, a
 * dark one, begins against the light border, along a row and a column through
 * the cell's middle.
 */
static void marker_settle(const struct plane *p, struct marker *m)
{
    int mid_x = m->x + m->cell / 2;
    int mid_y = m->y + m->cell * MARKER_TALL / 2;
    int dark = sample(p, mid_x, mid_y);
    int light = sample(p, m->x + m->cell * 3 + m->cell / 2, mid_y);
    int level = (dark + light) / 2;
    const uint8_t *row = p->data + (size_t)mid_y * (size_t)p->stride;
    int x = mid_x;
    int y = mid_y;

    while (x > 0 && row[x - 1] < level)
        x--;
    while (y > 0 && p->data[(size_t)(y - 1) * (size_t)p->stride + (size_t)mid_x] < level)
        y--;
    m->x = x;
    m->y = y;
}

int marker_find(const struct plane *p, struct area in, int cell, struct marker *out)
{
    static const int widths[] = {8, 16, 10, 12, 14, 20, 24, 32};
    size_t k;
    int x;
    int y;

    for (k = 0; k < sizeof(widths) / sizeof(widths[0]); k++) {
        int c = cell ? cell : widths[k];

        for (y = in.y; y < in.y + in.h; y++) {
            for (x = in.x; x < in.x + in.w; x++) {
                int value = marker_read(p, x, y, c);

                if (value >= 0) {
                    out->value = value;
                    out->x = x;
                    out->y = y;
                    out->cell = c;
                    marker_settle(p, out);
                    return 0;
                }
            }
        }
        if (cell)
            break;
    }
    return -1;
}

size_t picture_changed(const struct plane *a, const struct plane *b, struct area *bounds)
{
    int left = a->w;
    int top = a->h;
    int right = 0;
    int bottom = 0;
    size_t count = 0;
    int x;
    int y;

    for (y = 0; y < a->h; y++) {
        const uint8_t *pa = a->data + (size_t)y * (size_t)a->stride;
        const uint8_t *pb = b->data + (size_t)y * (size_t)b->stride;

        for (x = 0; x < a->w; x++) {
            if (abs(pa[x] - pb[x]) <= NOISE)
                continue;
            count++;
            left = x < left ? x : left;
            right = x >= right ? x + 1 : right;
            top = y < top ? y : top;
            bottom = y + 1;
        }
    }
    if (bounds) {
        bounds->x = count ? left : 0;
        bounds->y = count ? top : 0;
        bounds->w = count ? right - left : 0;
        bounds->h = count ? bottom - top : 0;
    }
    return count;
}

double picture_share(const struct plane *before, const struct plane *final,
                     const struct plane *now)
{
    size_t all = 0;
    size_t shown = 0;
    int x;
    int y;

    for (y = 0; y < now->h; y++) {
        const uint8_t *pb = before->data + (size_t)y * (size_t)before->stride;
        const uint8_t *pf = final->data + (size_t)y * (size_t)final->stride;
        const uint8_t *pn = now->data + (size_t)y * (size_t)now->stride;

        for (x = 0; x < now->w; x++) {
            if (abs(pb[x] - pf[x]) <= NOISE)
                continue;
            all++;
            if (abs(pn[x] - pf[x]) < abs(pn[x] - pb[x]))
                shown++;
        }
    }
    return all ? (double)shown / (double)all : 0.0;
}

/** The similarity of one block of 8 by 8 pixels, or 2 when `ref` has no ink. */
static double block_ssim(const uint8_t *ref, int ref_stride, const uint8_t *now, int now_stride)
{
    const double c1 = 6.5025; /* (0.01 * 255)^2 */
    const double c2 = 58.5225; /* (0.03 * 255)^2 */
    unsigned sa = 0;
    unsigned sb = 0;
    unsigned saa = 0;
    unsigned sbb = 0;
    unsigned sab = 0;
    double ma;
    double mb;
    double va;
    double vb;
    double cov;
    int i;
    int j;

    for (j = 0; j < 8; j++, ref += ref_stride, now += now_stride) {
        for (i = 0; i < 8; i++) {
            unsigned a = ref[i];
            unsigned b = now[i];

            sa += a;
            sb += b;
            saa += a * a;
            sbb += b * b;
            sab += a * b;
        }
    }
    ma = sa / 64.0;
    mb = sb / 64.0;
    va = saa / 64.0 - ma * ma;
    vb = sbb / 64.0 - mb * mb;
    cov = sab / 64.0 - ma * mb;
    if (va < INK)
        return 2.0;
    return ((2 * ma * mb + c1) * (2 * cov + c2)) / ((ma * ma + mb * mb + c1) * (va + vb + c2));
}

double picture_ssim(const struct plane *ref, const struct plane *now, struct area in)
{
    double sum = 0.0;
    size_t blocks = 0;
    int x;
    int y;

    for (y = in.y; y + 8 <= in.y + in.h && y + 8 <= ref->h; y += 4) {
        for (x = in.x; x + 8 <= in.x + in.w && x + 8 <= ref->w; x += 4) {
            double s = block_ssim(ref->data + (size_t)y * (size_t)ref->stride + x, ref->stride,
                                  now->data + (size_t)y * (size_t)now->stride + x, now->stride);

            if (s > 1.5)
                continue;
            sum += s;
            blocks++;
        }
    }
    return blocks ? sum / (double)blocks : 1.0;
}
