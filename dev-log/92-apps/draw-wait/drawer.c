/* A client that draws a small batch every 20 ms on objects it holds, beside
 * a load that takes the machine's memory: how long each of its calls takes.
 * Its own memory is locked, so that a long call is the driver's. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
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

/* NOLOCK takes no lock of the driver's, so it shows the scheduler's share;
 * DRAW has a length, so the parser takes a shadow; BARE has none. */
enum kind { NOLOCK, DRAW, BARE, WAIT, KINDS };
static const char *const names[KINDS] = {"no lock", "draw", "draw, no shadow", "wait"};
static struct {
    unsigned long calls, bad, over20, over100, over500;
    int last;
    double longest;
} t[KINDS];
static volatile sig_atomic_t done;
static int gpu = -1;
static double began, at_s[64], ms[64];
static int nlong;

static void stop(int s) { (void)s; done = 1; }

static double now(void)
{
    struct timespec s;
    clock_gettime(CLOCK_MONOTONIC, &s);
    return (double)s.tv_sec + (double)s.tv_nsec / 1e9;
}

static void timed(enum kind k, unsigned long req, void *arg)
{
    double s = now(), took;
    int rc = ioctl(gpu, req, arg), err = errno;

    took = now() - s;
    t[k].calls++;
    if (rc != 0) t[k].bad++, t[k].last = err;
    if (k == DRAW && took > 0.02 && nlong < 64) at_s[nlong] = s - began, ms[nlong++] = took * 1e3;
    t[k].over20 += took > 0.02, t[k].over100 += took > 0.1, t[k].over500 += took > 0.5;
    if (took > t[k].longest) t[k].longest = took;
}

int main(int argc, char **argv)
{
    double end = now() + (argc > 1 ? atof(argv[1]) : 20), next;
    double every = (argc > 2 ? atof(argv[2]) : 20) / 1e3;
    static const uint32_t bbe[2] = {0x05000000, 0};
    struct drm_i915_gem_create c;
    struct drm_i915_gem_pwrite w = {0};
    struct drm_i915_gem_set_domain d = {0};
    struct drm_i915_gem_exec_object2 o[2];
    struct drm_i915_gem_execbuffer2 e = {0};
    struct drm_i915_gem_wait g = {0};
    struct drm_version v;
    char path[32], name[8];
    uint32_t h[2];
    int i, fd;

    if ((fd = open("/proc/self/oom_score_adj", O_WRONLY)) >= 0) {
        if (write(fd, "-1000", 5) != 5) perror("drawer: oom_score_adj");
        close(fd);
    }
    for (i = 128; i < 138 && gpu < 0; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        if ((gpu = open(path, O_RDWR | O_CLOEXEC)) < 0) continue;
        memset(&v, 0, sizeof(v)), memset(name, 0, sizeof(name));
        v.name = name, v.name_len = sizeof(name) - 1;
        if (ioctl(gpu, DRM_IOCTL_VERSION, &v) != 0 || strcmp(name, "i915") != 0) close(gpu), gpu = -1;
    }
    for (i = 0; i < 2; i++) {
        memset(&c, 0, sizeof(c));
        c.size = 64 * 4096;
        if (ioctl(gpu, DRM_IOCTL_I915_GEM_CREATE, &c) != 0) { perror("drawer: create"); return 2; }
        h[i] = c.handle;
        d.handle = c.handle;
        d.read_domains = d.write_domain = I915_GEM_DOMAIN_CPU;
        if (ioctl(gpu, DRM_IOCTL_I915_GEM_SET_DOMAIN, &d) != 0) { perror("drawer: pages"); return 2; }
    }
    w.handle = h[1], w.size = sizeof(bbe), w.data_ptr = (uintptr_t)bbe;
    if (ioctl(gpu, DRM_IOCTL_I915_GEM_PWRITE, &w) != 0) { perror("drawer: batch"); return 2; }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) perror("drawer: mlockall");
    signal(SIGTERM, stop);
    e.buffers_ptr = (uintptr_t)o, e.buffer_count = 2, e.flags = I915_EXEC_RENDER;
    g.bo_handle = h[1];
    began = now();
    for (next = now(), i = 0; now() < end && !done; i++) {
        memset(&v, 0, sizeof(v));
        timed(NOLOCK, DRM_IOCTL_VERSION, &v);
        memset(o, 0, sizeof(o));
        o[0].handle = h[0], o[1].handle = h[1];
        e.batch_len = i & 1 ? 0 : 8;
        timed(i & 1 ? BARE : DRAW, DRM_IOCTL_I915_GEM_EXECBUFFER2, &e);
        g.timeout_ns = 1000000000;
        timed(WAIT, DRM_IOCTL_I915_GEM_WAIT, &g);
        next += every;
        if (now() < next) usleep((useconds_t)((next - now()) * 1e6)); else next = now();
    }
    for (i = 0; i < KINDS; i++)
        printf("drawer: %s: %lu calls, %lu refused (%s), over 20/100/500 ms: %lu/%lu/%lu, the longest %.1f ms\n",
               names[i], t[i].calls, t[i].bad, t[i].bad ? strerror(t[i].last) : "none", t[i].over20,
               t[i].over100, t[i].over500, t[i].longest * 1e3);
    printf("drawer: long draws, s:ms:");
    for (i = 0; i < nlong; i++) printf(" %.1f:%.0f", at_s[i], ms[i]);
    printf("\n");
    return 0;
}
