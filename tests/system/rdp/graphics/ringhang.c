/*
 * ring-hang: hang an engine of an Intel GPU of graphics version 6 or 7 with
 * a batch that jumps to itself, wait for the driver to reset the engine, and
 * report how the batch ended, for the check of a video ring's reset under
 * the RDP encoders.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <linux/sync_file.h>

#include <i915_drm.h>

#define MI_ARB_CHECK          (0x05u << 23)
#define MI_BATCH_BUFFER_END   (0x0au << 23)
#define MI_BATCH_BUFFER_START (0x31u << 23)
#define MI_BATCH_NON_SECURE   (1u << 8) /* through the context's GTT */

static int fd = -1;

/** Read CLOCK_MONOTONIC in nanoseconds. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

/** Make an ioctl again while a signal interrupts it: 0 or -errno. */
static int call(unsigned long op, void *arg)
{
    int rc;

    do {
        rc = ioctl(fd, op, arg);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    return rc < 0 ? -errno : 0;
}

/** GET_PARAM's value of `which`, or -1 when the driver does not have it. */
static int param(int32_t which)
{
    struct drm_i915_getparam p;
    int value = -1;

    memset(&p, 0, sizeof(p));
    p.param = which;
    p.value = &value;
    return call(DRM_IOCTL_I915_GETPARAM, &p) == 0 ? value : -1;
}

/** Name an engine as execbuffer's flags select it, or return 0. */
static uint64_t engine(const char *name)
{
    if (strcmp(name, "render") == 0)
        return I915_EXEC_RENDER;
    if (strcmp(name, "blt") == 0)
        return I915_EXEC_BLT;
    if (strcmp(name, "bsd") == 0)
        return I915_EXEC_BSD;
    if (strcmp(name, "vebox") == 0)
        return I915_EXEC_VEBOX;
    return 0;
}

/**
 * Wait up to `seconds` for the batch object to go idle, in slices of a
 * second, each a waiter from which the driver's heartbeat runs. Returns 0
 * once it is idle, -ETIME when it is still busy, or -errno.
 */
static int wait_idle(uint32_t handle, unsigned seconds)
{
    uint64_t end = now_ns() + (uint64_t)seconds * 1000000000u;
    struct drm_i915_gem_wait w;
    int rc;

    do {
        memset(&w, 0, sizeof(w));
        w.bo_handle = handle;
        w.timeout_ns = 1000000000;
        rc = call(DRM_IOCTL_I915_GEM_WAIT, &w);
    } while (rc == -ETIME && now_ns() < end);
    return rc;
}

/**
 * Open `node` and check that its driver resets a hang and has the engine
 * `ring`, called `name`. Returns 0, or 2 after saying why not.
 */
static int open_device(const char *node, uint64_t ring, const char *name)
{
    fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "ring-hang: %s: %s\n", node, strerror(errno));
        return 2;
    }
    /* Only a driver that resets a hang ends the batch; on another the
     * engine would stay hung until a reboot. */
    if (param(I915_PARAM_HAS_GPU_RESET) <= 0) {
        fprintf(stderr, "ring-hang: %s: the driver resets no hang\n", node);
        return 2;
    }
    if ((ring == I915_EXEC_BSD && param(I915_PARAM_HAS_BSD) <= 0) ||
        (ring == I915_EXEC_BLT && param(I915_PARAM_HAS_BLT) <= 0) ||
        (ring == I915_EXEC_VEBOX && param(I915_PARAM_HAS_VEBOX) <= 0)) {
        fprintf(stderr, "ring-hang: %s: no %s engine\n", node, name);
        return 2;
    }
    return 0;
}

/**
 * Run on `ring`, in a context of its own, a batch that jumps to itself.
 * Sets *ctx, *handle and *fence, the batch's out-fence. Returns 0 or -errno.
 */
static int submit(uint64_t ring, uint32_t *ctx, uint32_t *handle, int *fence)
{
    uint32_t batch[4] = {MI_ARB_CHECK, MI_BATCH_BUFFER_START | MI_BATCH_NON_SECURE, 0,
                         MI_BATCH_BUFFER_END};
    struct drm_i915_gem_relocation_entry reloc;
    struct drm_i915_gem_exec_object2 obj;
    struct drm_i915_gem_execbuffer2 eb;
    struct drm_i915_gem_context_create c;
    struct drm_i915_gem_create create;
    struct drm_i915_gem_pwrite pwrite;
    int rc;

    memset(&c, 0, sizeof(c));
    memset(&create, 0, sizeof(create));
    create.size = 4096;
    if ((rc = call(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &c)) ||
        (rc = call(DRM_IOCTL_I915_GEM_CREATE, &create)))
        return rc;
    memset(&pwrite, 0, sizeof(pwrite));
    pwrite.handle = create.handle;
    pwrite.size = sizeof(batch);
    pwrite.data_ptr = (uintptr_t)batch;
    if ((rc = call(DRM_IOCTL_I915_GEM_PWRITE, &pwrite)))
        return rc;
    /* The jump's address is the batch's own, written by the driver. */
    memset(&reloc, 0, sizeof(reloc));
    reloc.target_handle = create.handle;
    reloc.offset = 2 * sizeof(uint32_t);
    reloc.presumed_offset = UINT64_MAX;
    reloc.read_domains = I915_GEM_DOMAIN_COMMAND;
    memset(&obj, 0, sizeof(obj));
    obj.handle = create.handle;
    obj.relocation_count = 1;
    obj.relocs_ptr = (uintptr_t)&reloc;
    /* No length, so that the batch is not parsed but runs as it is, as
     * IGT's spinner does on graphics version 7. */
    memset(&eb, 0, sizeof(eb));
    eb.buffers_ptr = (uintptr_t)&obj;
    eb.buffer_count = 1;
    eb.flags = ring | I915_EXEC_FENCE_OUT;
    eb.rsvd1 = c.ctx_id;
    eb.rsvd2 = UINT64_MAX;
    if ((rc = call(DRM_IOCTL_I915_GEM_EXECBUFFER2_WR, &eb)))
        return rc;
    *ctx = c.ctx_id;
    *handle = create.handle;
    *fence = (int)(eb.rsvd2 >> 32);
    return 0;
}

/**
 * Wait up to `seconds` for the batch to end and print how it ended. A reset
 * ends the guilty batch with an error and charges its context. Returns 0
 * when it did, 1 when the batch ended otherwise or still runs, or -errno.
 */
static int judge(uint32_t ctx, uint32_t handle, int fence, unsigned seconds)
{
    struct drm_i915_reset_stats stats;
    struct sync_file_info info;
    uint64_t start = now_ns();
    int rc = wait_idle(handle, seconds);

    if (rc == -ETIME) {
        printf("ring-hang: result: fail: no reset in %u s; the batch still runs\n", seconds);
        return 1;
    }
    memset(&info, 0, sizeof(info));
    memset(&stats, 0, sizeof(stats));
    stats.ctx_id = ctx;
    if (!rc && ioctl(fence, SYNC_IOC_FILE_INFO, &info) < 0)
        rc = -errno;
    if (!rc)
        rc = call(DRM_IOCTL_I915_GET_RESET_STATS, &stats);
    if (rc)
        return rc;
    rc = info.status < 0 && stats.batch_active > 0;
    printf("ring-hang: result: %s: ended after %.3f s, fence %s, context's hangs %u\n",
           rc ? "pass" : "fail", (double)(now_ns() - start) / 1e9,
           info.status < 0 ? strerror(-info.status) : "signalled", stats.batch_active);
    return !rc;
}

/** ring-hang [-e render|blt|bsd|vebox] [-t SECONDS] [RENDER_NODE] */
int main(int argc, char **argv)
{
    const char *node = getenv("RDP_RENDER_NODE"), *name = "bsd";
    unsigned seconds = 30;
    uint32_t ctx, handle;
    uint64_t ring;
    int opt, rc, fence;

    while ((opt = getopt(argc, argv, "e:t:")) != -1) {
        if (opt == 'e')
            name = optarg;
        else if (opt == 't' && atoi(optarg) > 0)
            seconds = (unsigned)atoi(optarg);
        else
            goto usage;
    }
    if (optind < argc)
        node = argv[optind++];
    if (!node || !*node)
        node = "/dev/dri/renderD128";
    ring = engine(name);
    if (optind != argc || !ring)
        goto usage;
    if (open_device(node, ring, name))
        return 2;
    rc = submit(ring, &ctx, &handle, &fence);
    if (!rc) {
        printf("ring-hang: hung: %s, context %u\n", name, ctx);
        fflush(stdout);
        rc = judge(ctx, handle, fence, seconds);
    }
    if (rc >= 0)
        return rc;
    fprintf(stderr, "ring-hang: %s: %s\n", node, strerror(-rc));
    return 2;

usage:
    fputs("usage: ring-hang [-e render|blt|bsd|vebox] [-t seconds] [render-node]\n", stderr);
    return 2;
}
