/* A client whose blitter draws are read back, beside a load that takes the
 * machine's memory: every 20 ms a new buffer filled by the blitter in a color
 * of its own and read by the processor, and one the processor wrote, copied by
 * the blitter and read. Its last line counts the wrong pixels and the refused
 * calls; it exits 1 when either is not 0. Its own memory is locked. */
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

#define PAGES 64u  /* a buffer: 256 KiB, a row of 1024 pixels a page */
#define ROW   1024u

static int gpu = -1;
static volatile sig_atomic_t done;
static unsigned long pixels, wrong, refused, calls, late;
static double longest;

static void stop(int s) { (void)s; done = 1; }

static double now(void)
{
    struct timespec s;
    clock_gettime(CLOCK_MONOTONIC, &s);
    return (double)s.tv_sec + (double)s.tv_nsec / 1e9;
}

/* A call as libdrm makes it, again when a signal or the driver asks: 0, or its
 * error, which is counted and named. */
static int call(const char *what, unsigned long req, void *arg)
{
    double s = now(), took;
    int rc;

    while ((rc = ioctl(gpu, req, arg) == 0 ? 0 : errno) == EINTR || rc == EAGAIN) {}
    took = now() - s;
    calls++, late += took > 0.02;
    if (took > longest) longest = took;
    if (rc != 0 && refused++ < 10) printf("drawcheck: %s: %s\n", what, strerror(rc));
    return rc;
}

static uint32_t create(uint32_t pages)
{
    struct drm_i915_gem_create c = {0};
    c.size = (uint64_t)pages * 4096;
    return call("create", DRM_IOCTL_I915_GEM_CREATE, &c) ? 0 : c.handle;
}

static void drop(uint32_t h)
{
    struct drm_gem_close c = {0};
    c.handle = h;
    if (h) call("close", DRM_IOCTL_GEM_CLOSE, &c);
}

/* The buffer mapped, in the processor's domain, for a write when `write`. */
static uint32_t *map(uint32_t h, int write)
{
    struct drm_i915_gem_mmap_offset m = {0};
    struct drm_i915_gem_set_domain d = {0};
    void *p;

    d.handle = h, d.read_domains = I915_GEM_DOMAIN_CPU, d.write_domain = write ? I915_GEM_DOMAIN_CPU : 0;
    m.handle = h, m.flags = I915_MMAP_OFFSET_WB;
    if (call("set_domain", DRM_IOCTL_I915_GEM_SET_DOMAIN, &d) || call("mmap offset", DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m))
        return NULL;
    p = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)m.offset);
    if (p == MAP_FAILED) { perror("drawcheck: mmap"); refused++; return NULL; }
    return p;
}

/* `dst` filled with `color`, or with `src` when it is not 0, by the blitter;
 * `parsed` gives the batch its length, so that the parser copies it. */
static int blit(uint32_t dst, uint32_t src, uint32_t color, int parsed)
{
    struct drm_i915_gem_relocation_entry r[2];
    struct drm_i915_gem_exec_object2 o[3];
    struct drm_i915_gem_execbuffer2 e = {0};
    struct drm_i915_gem_pwrite w = {0};
    uint32_t b[12] = {0}, n = 0, k = 0, batch = create(1);
    int rc;

    if (!batch) return -1;
    memset(r, 0, sizeof(r)), memset(o, 0, sizeof(o));
    b[n++] = 2u << 29 | (src ? 0x53u : 0x50u) << 22 | 3u << 20 | (src ? 6u : 4u); /* XY_SRC_COPY or XY_COLOR */
    b[n++] = 3u << 24 | (src ? 0xccu : 0xf0u) << 16 | ROW * 4;
    b[n++] = 0;
    b[n++] = PAGES << 16 | ROW;
    r[0].offset = n++ * 4, r[0].target_handle = dst, r[0].presumed_offset = ~0ull;
    r[0].read_domains = r[0].write_domain = I915_GEM_DOMAIN_RENDER;
    b[n++] = src ? 0 : color;
    if (src) {
        b[n++] = ROW * 4;
        r[1].offset = n++ * 4, r[1].target_handle = src, r[1].presumed_offset = ~0ull;
        r[1].read_domains = I915_GEM_DOMAIN_RENDER;
    }
    b[n++] = 0x05000000; /* MI_BATCH_BUFFER_END */
    n += n & 1;
    w.handle = batch, w.size = n * 4, w.data_ptr = (uintptr_t)b;
    rc = call("pwrite", DRM_IOCTL_I915_GEM_PWRITE, &w);
    o[k++].handle = dst;
    if (src) o[k++].handle = src;
    o[k].handle = batch, o[k].relocation_count = src ? 2 : 1, o[k++].relocs_ptr = (uintptr_t)r;
    e.buffers_ptr = (uintptr_t)o, e.buffer_count = k, e.flags = I915_EXEC_BLT, e.batch_len = parsed ? n * 4 : 0;
    if (rc == 0) rc = call("execbuffer2", DRM_IOCTL_I915_GEM_EXECBUFFER2, &e);
    drop(batch);
    return rc;
}

static void check(const char *how, uint32_t h, uint32_t color)
{
    uint32_t *p = map(h, 0), i, first = 0, bad = 0;

    if (!p) return;
    for (i = 0; i < PAGES * ROW; i++)
        if (((volatile uint32_t *)p)[i] != color && bad++ == 0) first = i;
    pixels += PAGES * ROW, wrong += bad;
    if (bad && wrong < 20ul * PAGES * ROW)
        printf("drawcheck: WRONG: %s: %u of %u pixels, pixel %u is %08x for %08x\n", how, bad, PAGES * ROW, first, p[first], color);
    munmap(p, PAGES * 4096);
}

int main(int argc, char **argv)
{
    double end = now() + (argc > 1 ? atof(argv[1]) : 45), next;
    uint32_t color = (uint32_t)getpid() << 16, i, a, b, *p;
    unsigned long rounds = 0;
    struct drm_version v;
    char path[32], name[8];
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if ((fd = open("/proc/self/oom_score_adj", O_WRONLY)) >= 0) {
        if (write(fd, "-1000", 5) != 5) perror("drawcheck: oom_score_adj");
        close(fd);
    }
    for (i = 128; i < 138 && gpu < 0; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%u", i);
        if ((gpu = open(path, O_RDWR | O_CLOEXEC)) < 0) continue;
        memset(&v, 0, sizeof(v)), memset(name, 0, sizeof(name));
        v.name = name, v.name_len = sizeof(name) - 1;
        if (ioctl(gpu, DRM_IOCTL_VERSION, &v) != 0 || strcmp(name, "i915") != 0) close(gpu), gpu = -1;
    }
    if (gpu < 0) { fprintf(stderr, "drawcheck: no i915 render node\n"); return 2; }
    if (mlockall(MCL_CURRENT) != 0) perror("drawcheck: mlockall");
    signal(SIGTERM, stop), signal(SIGINT, stop);
    for (next = now(); now() < end && !done; rounds++) {
        a = create(PAGES), b = create(PAGES);
        if (a && b) {
            if (blit(a, 0, ++color, rounds & 1) == 0) check("filled by the blitter", a, color);
            if ((p = map(a, 1)) != NULL) {
                for (++color, i = 0; i < PAGES * ROW; i++) p[i] = color;
                munmap(p, PAGES * 4096);
                if (blit(b, a, 0, rounds & 1) == 0) check("written by the processor, copied by the blitter", b, color);
            }
        }
        drop(a), drop(b);
        next += 0.02;
        if (now() < next) usleep((useconds_t)((next - now()) * 1e6)); else next = now();
    }
    printf("drawcheck: %lu rounds, %lu calls, %lu over 20 ms, the longest %.0f ms\n", rounds, calls, late, longest * 1e3);
    printf("drawcheck: %s: %lu pixels read, %lu wrong, %lu calls refused\n",
           wrong || refused || !pixels ? "FAIL" : "PASS", pixels, wrong, refused);
    return wrong || refused || !pixels;
}
