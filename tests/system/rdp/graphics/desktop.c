/* Verify a running compositor's pictures by rebuilding each one from damage. */

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture.h"
#include "pattern.h"

/** Copy just the visible RGB bytes inside a reported rectangle. */
static void copy_rect(uint8_t *reference, const struct rdp_frame *f, const struct rdp_rect *r)
{
    int y;

    assert(r->x >= 0 && r->y >= 0 && r->w > 0 && r->h > 0);
    assert(r->x + r->w <= (int32_t)f->width && r->y + r->h <= (int32_t)f->height);
    for (y = r->y; y < r->y + r->h; y++) {
        const uint8_t *src = f->data + (size_t)y * f->stride + r->x * 4;
        uint8_t *dst = reference + ((size_t)y * f->width + r->x) * 4;

        memcpy(dst, src, (size_t)r->w * 4);
    }
}

/** Compare every pixel after applying the advertised damage. */
static void compare(uint8_t *reference, const struct rdp_frame *f)
{
    int i;
    uint32_t x, y;

    if (f->flags & RDP_FRAME_FULL)
        copy_rect(reference, f, &(struct rdp_rect){0, 0, f->width, f->height});
    for (i = 0; i < f->ndamage; i++)
        copy_rect(reference, f, &f->damage[i]);
    for (y = 0; y < f->height; y++) {
        const uint8_t *src = f->data + (size_t)y * f->stride;
        const uint8_t *dst = reference + (size_t)y * f->width * 4;

        for (x = 0; x < f->width; x++, src += 4, dst += 4)
            assert(memcmp(src, dst, 3) == 0);
    }
}

/** Read a complete picture from the source's ordinary poll loop. */
static int pull(struct rdp_capture *cap, struct rdp_frame *f, int full)
{
    const struct rdp_capture_ops *ops = cap->ops;
    struct pollfd pfd = {.fd = ops->get_fd(cap), .events = POLLIN};
    int rc = ops->request(cap, full);

    while (!rc) {
        int bits;

        if (poll(&pfd, 1, -1) < 0)
            return -errno;
        bits = ops->dispatch(cap);
        if (bits < 0)
            return bits;
        if (bits & RDP_CAPTURE_CURSOR) {
            struct rdp_cursor cursor;

            if (ops->cursor)
                ops->cursor(cap, &cursor);
        }
        if (bits & RDP_CAPTURE_FRAME)
            return ops->acquire(cap, f);
    }
    return rc;
}

/** Capture advancing pattern steps, leaving one picture unsent. */
static int inspect(struct rdp_capture *cap)
{
    uint8_t *reference = NULL;
    uint32_t width = 0, height = 0;
    unsigned seen = 0;
    uint16_t previous = 0;
    const struct rdp_capture_ops *ops = cap->ops;

    while (seen < 12) {
        struct rdp_frame f;
        struct pattern_reading step;
        int rc, sent = 1;

        rc = pull(cap, &f, !reference);
        if (rc) {
            fprintf(stderr, "rdp-graphics: %s capture: %s\n", ops->name, strerror(-rc));
            free(reference);
            return 1;
        }
        assert(f.kind == RDP_FRAME_MEMORY && f.data && f.stride >= f.width * 4);
        if (width != f.width || height != f.height) {
            uint8_t *new_reference = realloc(reference, (size_t)f.width * f.height * 4);

            assert(new_reference && (f.flags & RDP_FRAME_FULL));
            if (reference)
                assert(f.flags & RDP_FRAME_RESIZE);
            reference = new_reference;
            width = f.width;
            height = f.height;
        }
        pattern_read(f.data, f.width / 8, f.height / 8, 32, f.stride * 8,
                     f.format != RDP_FORMAT_XBGR8888, &step);
        if (step.found) {
            assert(step.others == 0);
            if (!seen || step.step != previous) {
                assert(!seen || (uint16_t)(step.step - previous) < 32768);
                previous = step.step;
                sent = ++seen != 4;
            }
        }
        if (sent)
            compare(reference, &f);
        ops->release(cap, &f, sent);
    }
    printf("rdp-graphics: %s: %ux%u, %u advancing pictures, pass\n", ops->name, width, height,
           seen);
    free(reference);
    return 0;
}

/** desktop-case SOURCE ARG, with the test pattern running full screen. */
int main(int argc, char **argv)
{
    const struct rdp_capture_ops *ops;
    struct rdp_capture *cap;
    int rc;

    if (argc != 3 || !(ops = rdp_capture_find(argv[1]))) {
        fputs("usage: desktop-case source arg\n", stderr);
        return 2;
    }
    rc = ops->open(argv[2], &cap);
    if (rc) {
        fprintf(stderr, "rdp-graphics: %s open: %s\n", ops->name, strerror(-rc));
        return 1;
    }
    rc = inspect(cap);
    ops->close(cap);
    return rc;
}
