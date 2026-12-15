/* Reconstruct a desktop from its reported damage and compare every pixel. */

#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture.h"
#include "damage.h"

/** Modify one pixel, using independent x and y coordinates. */
static void put(uint8_t *pixels, unsigned stride, unsigned x, unsigned y)
{
    uint8_t *p = pixels + (size_t)y * stride + x * 4;

    p[0] ^= 0xa5;
    p[1] ^= 0x5a;
    p[2] ^= 0xff;
}

/** Apply the outgoing rectangles and check the entire visible result. */
static void apply(const struct rdp_frame *f, uint8_t *reference, unsigned stride)
{
    unsigned y;
    int i;

    if (f->flags & RDP_FRAME_FULL) {
        assert(f->ndamage == 0);
        for (y = 0; y < f->height; y++)
            memcpy(reference + (size_t)y * stride, f->data + (size_t)y * f->stride, f->width * 4);
    }
    for (i = 0; i < f->ndamage; i++) {
        const struct rdp_rect *r = &f->damage[i];

        assert(r->x >= 0 && r->y >= 0 && r->w > 0 && r->h > 0);
        assert((unsigned)(r->x + r->w) <= f->width && (unsigned)(r->y + r->h) <= f->height);
        for (y = (unsigned)r->y; y < (unsigned)(r->y + r->h); y++)
            memcpy(reference + (size_t)y * stride + r->x * 4,
                   f->data + (size_t)y * f->stride + r->x * 4, (size_t)r->w * 4);
    }
    for (y = 0; y < f->height; y++)
        assert(memcmp(reference + (size_t)y * stride, f->data + (size_t)y * f->stride,
                      f->width * 4) == 0);
}

/** Compare padded rows with a producer list missing changes beyond four. */
static void compare(void)
{
    enum { WIDTH = 257, HEIGHT = 177, STRIDE = WIDTH * 4 + 20 };
    uint8_t *reference = calloc(HEIGHT, WIDTH * 4);
    uint8_t *pixels = calloc(HEIGHT, STRIDE);
    struct rdp_frame f = {.width = WIDTH, .height = HEIGHT, .stride = STRIDE, .data = pixels};
    struct rdp_damage damage = {0};
    unsigned i;

    assert(reference && pixels);
    for (i = 0; i < 45; i++) {
        unsigned x = (i % 8) * 32 + 2;
        unsigned y = (i / 8) * 32 + i % 7 + 4;

        put(pixels, STRIDE, x, y);
        if (i < 4)
            rdp_damage_add(&damage, (struct rdp_rect){x, y, 1, 1}, WIDTH, HEIGHT);
    }
    rdp_damage_add(&damage, (struct rdp_rect){-3, -5, 4, 6}, WIDTH, HEIGHT);
    rdp_damage_add(&damage, (struct rdp_rect){INT32_MAX, INT32_MAX, 9, 9}, WIDTH, HEIGHT);
    rdp_damage_compare(&damage, &f, reference, WIDTH * 4);
    rdp_damage_set_frame(&damage, &f);
    assert(f.ndamage > 0 && f.ndamage <= RDP_CAPTURE_MAX_RECTS);
    assert(!(f.flags & RDP_FRAME_FULL));
    apply(&f, reference, WIDTH * 4);

    damage = (struct rdp_damage){0};
    pixels[3] = 0xff;
    pixels[WIDTH * 4] = 0xff;
    rdp_damage_compare(&damage, &f, reference, WIDTH * 4);
    assert(damage.n == 0);
    free(pixels);
    free(reference);
}

/** Return the poll bits after a deterministic eventfd notification. */
static int dispatch(struct rdp_capture *cap)
{
    struct pollfd pfd = {.fd = cap->ops->get_fd(cap), .events = POLLIN};

    assert(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
    return cap->ops->dispatch(cap);
}

/** Check cursor-only delivery, unsent frames and new picture size. */
static void capture(void)
{
    struct rdp_capture *cap;
    const struct rdp_capture_ops *ops = rdp_capture_find("memory");
    struct rdp_frame f;
    struct rdp_cursor c;
    uint32_t width, height, stride;
    uint32_t arrow = 0xff123456;
    uint8_t reference[112 * 80 * 4] = {0};
    uint8_t *pixels;

    assert(ops != NULL && ops->open("112x80", &cap) == 0);
    assert(ops->request(cap, 0) == 0 && dispatch(cap) == RDP_CAPTURE_FRAME);
    assert(ops->acquire(cap, &f) == 0 && f.seq == 1 && (f.flags & RDP_FRAME_FULL));
    apply(&f, reference, 112 * 4);
    ops->release(cap, &f, 1);

    assert(ops->request(cap, 0) == 0);
    rdp_memory_cursor(cap, 19, 7, 1, &arrow, 1, 1, 0, 0);
    assert(dispatch(cap) == RDP_CAPTURE_CURSOR && ops->acquire(cap, &f) < 0);
    assert(ops->cursor(cap, &c) == 0 && c.visible && c.x == 19 && c.y == 7 && c.argb[0] == arrow);
    rdp_memory_cursor(cap, 21, 9, 1, NULL, 0, 0, 0, 0);
    assert(dispatch(cap) == RDP_CAPTURE_CURSOR && ops->cursor(cap, &c) == 0);
    assert(c.serial == 1 && c.x == 21 && c.y == 9);
    pixels = rdp_memory_pixels(cap, &width, &height, &stride);
    put(pixels, stride, 25, 65);
    rdp_memory_damage(cap, &(struct rdp_rect){25, 65, 1, 1});
    assert(dispatch(cap) == RDP_CAPTURE_FRAME && ops->acquire(cap, &f) == 0);
    ops->release(cap, &f, 0);
    put(pixels, stride, 29, 51);
    rdp_memory_damage(cap, &(struct rdp_rect){29, 51, 1, 1});
    put(pixels, stride, 104, 22);
    rdp_memory_damage(cap, &(struct rdp_rect){104, 22, 1, 1});
    assert(ops->request(cap, 0) == 0 && dispatch(cap) == RDP_CAPTURE_FRAME);
    assert(ops->acquire(cap, &f) == 0 && f.seq == 3 && f.ndamage == 3);
    apply(&f, reference, 112 * 4);
    ops->release(cap, &f, 1);
    assert(ops->resize(cap, 80, 63) == 0);
    assert(ops->request(cap, 0) == 0 && dispatch(cap) == RDP_CAPTURE_FRAME);
    assert(ops->acquire(cap, &f) == 0 && f.width == 80 && f.height == 63);
    assert((f.flags & (RDP_FRAME_RESIZE | RDP_FRAME_FULL)) == (RDP_FRAME_RESIZE | RDP_FRAME_FULL));
    apply(&f, reference, 112 * 4);
    ops->release(cap, &f, 1);
    ops->close(cap);
}

/** Check the reference after sparse damage, missed frames and resize. */
int main(void)
{
    compare();
    capture();
    puts("rdp-graphics: damage: pass");
    return 0;
}
