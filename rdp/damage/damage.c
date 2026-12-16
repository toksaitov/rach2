/* Collect desktop damage without losing changes when the list fills. */

#include <string.h>

#include "damage.h"

/** Clip `r` to the desktop. Returns 0 when nothing of it is left. */
static int clip(uint32_t width, uint32_t height, struct rdp_rect *r)
{
    int64_t x1 = r->x, y1 = r->y;
    int64_t x2 = x1 + r->w, y2 = y1 + r->h;

    if (x1 < 0)
        x1 = 0;
    if (y1 < 0)
        y1 = 0;
    if (x2 > (int64_t)width)
        x2 = width;
    if (y2 > (int64_t)height)
        y2 = height;
    if (x1 >= x2 || y1 >= y2)
        return 0;
    r->x = (int32_t)x1;
    r->y = (int32_t)y1;
    r->w = (int32_t)(x2 - x1);
    r->h = (int32_t)(y2 - y1);
    return 1;
}

/** The smallest rectangle that holds both. */
static struct rdp_rect bound(const struct rdp_rect *a, const struct rdp_rect *b)
{
    struct rdp_rect r;
    int32_t x2 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int32_t y2 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;

    r.x = a->x < b->x ? a->x : b->x;
    r.y = a->y < b->y ? a->y : b->y;
    r.w = x2 - r.x;
    r.h = y2 - r.y;
    return r;
}

/** Whether `outer` holds all of `inner`. */
static int holds(const struct rdp_rect *outer, const struct rdp_rect *inner)
{
    return inner->x >= outer->x && inner->y >= outer->y &&
           inner->x + inner->w <= outer->x + outer->w && inner->y + inner->h <= outer->y + outer->h;
}

/**
 * Add a clipped rectangle to `d`. A full list becomes one rectangle that
 * holds them all, which costs pixels but never loses a change.
 */
static void add_clipped(struct rdp_damage *d, const struct rdp_rect *r)
{
    int i;

    if (d->full)
        return;
    for (i = 0; i < d->n; i++) {
        if (holds(&d->rect[i], r))
            return;
        if (holds(r, &d->rect[i])) {
            d->rect[i] = d->rect[--d->n];
            i--;
        }
    }
    if (d->n == RDP_CAPTURE_MAX_RECTS) {
        struct rdp_rect all = *r;

        for (i = 0; i < d->n; i++)
            all = bound(&all, &d->rect[i]);
        d->rect[0] = all;
        d->n = 1;
        return;
    }
    d->rect[d->n++] = *r;
}

/** Add a rectangle after clipping it to the bounds of the picture. */
void rdp_damage_add(struct rdp_damage *d, struct rdp_rect r, uint32_t width, uint32_t height)
{
    if (clip(width, height, &r))
        add_clipped(d, &r);
}

/** Keep all changes made in either list. */
void rdp_damage_merge(struct rdp_damage *d, const struct rdp_damage *src)
{
    int i;

    if (src->full) {
        rdp_damage_full(d);
        return;
    }
    for (i = 0; i < src->n; i++)
        add_clipped(d, &src->rect[i]);
}

/** Replace the rectangle list with full damage. */
void rdp_damage_full(struct rdp_damage *d)
{
    d->full = 1;
    d->n = 0;
}

/** Compare the visible RGB pixels in a block, row by row. */
static int changed(const struct rdp_frame *f, const uint8_t *ref, uint32_t stride,
                   const struct rdp_rect *r)
{
    int y, x;

    for (y = r->y; y < r->y + r->h; y++) {
        const uint8_t *a = f->data + (size_t)y * f->stride + (size_t)r->x * 4;
        const uint8_t *b = ref + (size_t)y * stride + (size_t)r->x * 4;

        if (memcmp(a, b, (size_t)r->w * 4) == 0)
            continue;
        for (x = 0; x < r->w; x++, a += 4, b += 4)
            if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2])
                return 1;
    }
    return 0;
}

/** Compare full pictures in blocks to recover omissions from a producer. */
void rdp_damage_compare(struct rdp_damage *d, const struct rdp_frame *f,
                        const uint8_t *reference, uint32_t stride)
{
    const int block = 32;
    struct rdp_rect r;

    if (d->full)
        return;
    for (r.y = 0; r.y < (int32_t)f->height; r.y += block) {
        r.h = (int32_t)f->height - r.y;
        if (r.h > block)
            r.h = block;
        for (r.x = 0; r.x < (int32_t)f->width; r.x += block) {
            r.w = (int32_t)f->width - r.x;
            if (r.w > block)
                r.w = block;
            if (changed(f, reference, stride, &r))
                add_clipped(d, &r);
        }
    }
}

/** Put the list or the full-picture flag in the outgoing frame. */
void rdp_damage_set_frame(const struct rdp_damage *d, struct rdp_frame *f)
{
    if (d->full)
        f->flags |= RDP_FRAME_FULL;
    f->ndamage = d->n;
    memcpy(f->damage, d->rect, (size_t)d->n * sizeof(d->rect[0]));
}
