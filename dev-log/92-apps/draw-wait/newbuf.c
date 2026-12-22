/* newbuf.c: how long a new i915 buffer waits for its pages beside a load that
 * takes the machine's memory.
 *
 * Usage: newbuf SECONDS PAGES
 *
 * Four times a second it makes a buffer of PAGES pages, has SET_DOMAIN give it
 * its pages, and closes it, as pattern.c does for each picture it draws. Its
 * own memory is locked. The last line has the count, the refused calls, the
 * median, the ninth decile and the longest wait, and how many took over 0.5, 1
 * and 2 s. The exit status is 2 with no i915. */
#define _GNU_SOURCE
#include <errno.h>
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

#define MOST   100000u
#define PERIOD 0.25 /* seconds */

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

    return x < y ? -1 : x > y;
}

/* The render node of the i915, or -1. */
static int open_i915(void)
{
    int i;

    for (i = 128; i < 138; i++) {
        struct drm_version v = {0};
        char path[32], driver[8] = "";
        int fd;

        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0) continue;
        v.name = driver, v.name_len = sizeof(driver) - 1;
        if (ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(driver, "i915") == 0) return fd;
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv)
{
    unsigned n = 0, refused = 0, i, over[3] = {0, 0, 0};
    uint64_t pages;
    double end;
    int gpu;

    if (argc != 3 || (pages = strtoull(argv[2], NULL, 10)) == 0) {
        fputs("usage: newbuf SECONDS PAGES\n", stderr);
        return 2;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) perror("newbuf: mlockall");
    if ((gpu = open_i915()) < 0) {
        fputs("newbuf: no i915\n", stderr);
        return 2;
    }
    end = now() + atof(argv[1]);
    while (now() < end && n < MOST) {
        struct drm_i915_gem_create c = {0};
        struct drm_i915_gem_set_domain d = {0};
        struct drm_gem_close gone = {0};
        double begin = now();
        int rc;

        c.size = pages * 4096;
        rc = ioctl(gpu, DRM_IOCTL_I915_GEM_CREATE, &c);
        if (rc == 0) {
            d.handle = gone.handle = c.handle;
            d.read_domains = d.write_domain = I915_GEM_DOMAIN_GTT;
            while ((rc = ioctl(gpu, DRM_IOCTL_I915_GEM_SET_DOMAIN, &d)) != 0 && (errno == EINTR || errno == EAGAIN)) {}
        }
        took[n] = now() - begin;
        refused += rc != 0;
        for (i = 0; i < 3; i++) over[i] += took[n] > 0.5 * (1 << i);
        if (gone.handle) ioctl(gpu, DRM_IOCTL_GEM_CLOSE, &gone);
        if (took[n] < PERIOD) usleep((useconds_t)((PERIOD - took[n]) * 1e6));
        n++;
    }
    if (n == 0) return 0;
    qsort(took, n, sizeof(took[0]), shorter);
    printf("newbuf: %llu pages: %u buffers, %u refused, median %.0f ms, 90%% %.0f ms, longest %.0f ms, "
           "over 0.5/1/2 s: %u %u %u\n",
           (unsigned long long)pages, n, refused, took[n / 2] * 1e3, took[n * 9 / 10] * 1e3, took[n - 1] * 1e3, over[0],
           over[1], over[2]);
    return 0;
}
