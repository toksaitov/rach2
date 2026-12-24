/*
 * drawbuf.c: task 6865's stand-in for a program that draws on the i915, for
 * what the fix-up changed in that driver: the first touch of a buffer's map,
 * and the shrinker's dealing with buffers marked DONTNEED.
 *
 *   drawbuf SECONDS PAGES RATE
 *
 * RATE times a second it takes a buffer of PAGES pages from its cache of
 * four, as Mesa does: it marks it WILLNEED, and makes and maps a new one in
 * its place when the shrinker purged it; it stores into each page and marks
 * the buffer DONTNEED. The last line has the pictures, the buffers made, and
 * the median, the 99th percentile and the longest time of a picture. The exit
 * status is 2 with no i915.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/i915_drm.h>

#define MOST 100000

static double took[MOST];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int shorter(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

static int open_i915(void)
{
    char path[32], name[16];
    struct drm_version v;
    int i, fd;

    for (i = 128; i < 136; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
            continue;
        }
        memset(&v, 0, sizeof(v));
        memset(name, 0, sizeof(name));
        v.name = name;
        v.name_len = sizeof(name) - 1;
        if (ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "i915") == 0) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv)
{
    struct { uint32_t handle; unsigned char *map; } cache[4];
    struct drm_i915_gem_create make;
    struct drm_i915_gem_mmap_offset where;
    struct drm_i915_gem_madvise advice;
    struct drm_gem_close gone;
    struct timespec rest;
    size_t bytes, i;
    double end, start, left;
    long made = 0, refused = 0;
    int fd, n = 0, k;

    if (argc != 4 || atoi(argv[2]) < 1 || atoi(argv[3]) < 1) {
        fprintf(stderr, "usage: drawbuf SECONDS PAGES RATE\n");
        return 1;
    }
    bytes = (size_t)atoi(argv[2]) * 4096u;
    if ((fd = open_i915()) < 0) {
        fprintf(stderr, "drawbuf: no i915\n");
        return 2;
    }
    memset(cache, 0, sizeof(cache));
    end = now() + atof(argv[1]);
    while ((start = now()) < end && n < MOST) {
        k = n % 4;
        if (cache[k].handle) {
            memset(&advice, 0, sizeof(advice));
            advice.handle = cache[k].handle;
            advice.madv = I915_MADV_WILLNEED;
            if (ioctl(fd, DRM_IOCTL_I915_GEM_MADVISE, &advice) != 0 || !advice.retained) {
                munmap(cache[k].map, bytes);
                memset(&gone, 0, sizeof(gone));
                gone.handle = cache[k].handle;
                ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gone);
                cache[k].handle = 0;
            }
        }
        if (!cache[k].handle) {
            memset(&make, 0, sizeof(make));
            make.size = bytes;
            if (ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &make) != 0) {
                refused++;
                usleep(10000);
                continue;
            }
            memset(&where, 0, sizeof(where));
            where.handle = make.handle;
            where.flags = I915_MMAP_OFFSET_WB;
            if (ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &where) != 0 ||
                (cache[k].map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                     (off_t)where.offset)) == MAP_FAILED) {
                perror("drawbuf: map");
                return 1;
            }
            cache[k].handle = make.handle;
            made++;
        }
        for (i = 0; i < bytes; i += 4096u) {
            cache[k].map[i]++;
        }
        memset(&advice, 0, sizeof(advice));
        advice.handle = cache[k].handle;
        advice.madv = I915_MADV_DONTNEED;
        ioctl(fd, DRM_IOCTL_I915_GEM_MADVISE, &advice);
        took[n++] = now() - start;
        left = start + 1.0 / atoi(argv[3]) - now();
        if (left > 0) {
            rest.tv_sec = (time_t)left;
            rest.tv_nsec = (long)((left - (double)rest.tv_sec) * 1e9);
            nanosleep(&rest, NULL);
        }
    }
    qsort(took, (size_t)n, sizeof(took[0]), shorter);
    printf("drawbuf: %d pictures of %s pages, %ld buffers made, %ld refused, median %.1f ms, 99%% %.1f ms, "
           "longest %.1f ms\n", n, argv[2], made, refused, n ? took[n / 2] * 1e3 : 0.0,
           n ? took[(long)n * 99 / 100] * 1e3 : 0.0, n ? took[n - 1] * 1e3 : 0.0);
    return 0;
}
