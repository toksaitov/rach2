/*
 * capdump.c: rdp-capdump, which takes frames from a source of the RDP
 * server's capture interface and reports them, to try a source by itself.
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture.h"

/** Write a memory frame as a binary PPM. Returns 0, or -1 with a message. */
static int write_ppm(const char *path, const struct rdp_frame *f)
{
    FILE *fp;
    uint32_t x, y;

    if (f->kind != RDP_FRAME_MEMORY || !f->data) {
        fprintf(stderr, "rdp-capdump: %s: the frame is not in memory\n", path);
        return -1;
    }
    fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "rdp-capdump: %s: %s\n", path, strerror(errno));
        return -1;
    }
    fprintf(fp, "P6\n%u %u\n255\n", f->width, f->height);
    for (y = 0; y < f->height; y++) {
        const uint8_t *row = f->data + (size_t)y * f->stride;

        for (x = 0; x < f->width; x++) {
            /* XRGB8888 is B, G, R, X in memory. */
            putc(row[x * 4 + (f->format == RDP_FORMAT_XBGR8888 ? 0 : 2)], fp);
            putc(row[x * 4 + 1], fp);
            putc(row[x * 4 + (f->format == RDP_FORMAT_XBGR8888 ? 2 : 0)], fp);
        }
    }
    if (fclose(fp) != 0) {
        fprintf(stderr, "rdp-capdump: %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

/** Print one frame's line: its number, size, kind and damage. */
static void report(const struct rdp_frame *f, uint64_t first_ns)
{
    long pixels = 0;
    int i;

    for (i = 0; i < f->ndamage; i++)
        pixels += (long)f->damage[i].w * f->damage[i].h;
    if (f->flags & RDP_FRAME_FULL)
        pixels = (long)f->width * f->height;
    printf("frame %llu %ux%u %s%s%s rects %d pixels %ld at %.3f ms\n", (unsigned long long)f->seq,
           f->width, f->height, f->kind == RDP_FRAME_DMABUF ? "dmabuf" : "memory",
           (f->flags & RDP_FRAME_FULL) ? " full" : "",
           (f->flags & RDP_FRAME_RESIZE) ? " resize" : "", f->ndamage, pixels,
           (double)(f->time_ns - first_ns) / 1e6);
}

/** Take `count` frames from the source and write the last to `out`. */
static int run(const struct rdp_capture_ops *ops, struct rdp_capture *cap, long count,
               const char *out)
{
    struct pollfd pfd;
    uint64_t first_ns = 0;
    long got = 0;
    int rc = 0;

    pfd.fd = ops->get_fd(cap);
    pfd.events = POLLIN;
    if (ops->request(cap, 1) < 0)
        return -1;
    while (got < count) {
        struct rdp_frame f;
        int bits;

        if (poll(&pfd, 1, 10000) <= 0) {
            fprintf(stderr, "rdp-capdump: no frame in 10 s\n");
            return -1;
        }
        bits = ops->dispatch(cap);
        if (bits < 0) {
            fprintf(stderr, "rdp-capdump: dispatch: %s\n", strerror(-bits));
            return -1;
        }
        if (!(bits & RDP_CAPTURE_FRAME) || ops->acquire(cap, &f) < 0)
            continue;
        if (!first_ns)
            first_ns = f.time_ns;
        report(&f, first_ns);
        if (++got == count && out)
            rc = write_ppm(out, &f);
        ops->release(cap, &f, 1);
        if (got < count && ops->request(cap, 0) < 0)
            return -1;
    }
    return rc;
}

/** rdp-capdump SOURCE ARG [COUNT [OUT.ppm]] */
int main(int argc, char **argv)
{
    const struct rdp_capture_ops *ops;
    struct rdp_capture *cap;
    long count = 1;
    int err, rc;

    if (argc < 3 || argc > 5) {
        fprintf(stderr, "usage: rdp-capdump SOURCE ARG [COUNT [OUT.ppm]]\n");
        return 2;
    }
    ops = rdp_capture_find(argv[1]);
    if (!ops) {
        fprintf(stderr, "rdp-capdump: %s: no such source\n", argv[1]);
        return 2;
    }
    if (argc > 3)
        count = strtol(argv[3], NULL, 10);
    if (count < 1) {
        fprintf(stderr, "rdp-capdump: %s: not a count of frames\n", argv[3]);
        return 2;
    }
    err = ops->open(argv[2], &cap);
    if (err < 0) {
        fprintf(stderr, "rdp-capdump: %s %s: %s\n", argv[1], argv[2], strerror(-err));
        return 1;
    }
    rc = run(ops, cap, count, argc > 4 ? argv[4] : NULL);
    ops->close(cap);
    return rc == 0 ? 0 : 1;
}
