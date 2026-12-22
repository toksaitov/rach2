/* Force i915's refusal of memory while swap is free: processes that touch
 * more anonymous memory than the machine has keep the free count at the min
 * watermark, while graphics calls that need new pages, and one that needs
 * none, are made in turn and their errors counted. */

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
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/i915_drm.h>

#define PAGE      4096u
#define OBJ_BYTES (64u * PAGE)
#define HOGS      4

/* The calls compared: SET_DOMAIN of a new object, which only gives it its
 * pages; a batch that names a new object; a batch whose objects hold their
 * pages already, of which the driver makes a shadow for its command parser;
 * and the same batch with no length given, of which Rach2's makes none. */
enum kind { PIN, EXEC_NEW, EXEC_HELD, EXEC_BARE, KINDS };
static const char *const names[KINDS] = {"pin new", "exec new", "exec held", "exec held, no shadow"};

static struct {
    unsigned long calls, nomem, other;
    int last;       /* the last other error */
    double longest; /* seconds */
} tally[KINDS];

static int gpu = -1;
static uint32_t batch, held;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** The number after `name` in the file `path`, or 0. */
static unsigned long field(const char *path, const char *name)
{
    char line[256];
    unsigned long v = 0;
    size_t n = strlen(name);
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f))
        if (strncmp(line, name, n) == 0 && (line[n] == ':' || line[n] == ' ')) {
            v = strtoul(line + n + 1, NULL, 10);
            break;
        }
    if (f)
        fclose(f);
    return v;
}

static void die(const char *what)
{
    fprintf(stderr, "gemforce: %s: %s\n", what, strerror(errno));
    exit(2);
}

/** Open the render node whose driver is i915. */
static void find_gpu(void)
{
    char path[32], name[8];
    struct drm_version v;
    int i;

    for (i = 128; i < 138; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        gpu = open(path, O_RDWR | O_CLOEXEC);
        if (gpu < 0)
            continue;
        memset(&v, 0, sizeof(v));
        memset(name, 0, sizeof(name));
        v.name = name;
        v.name_len = sizeof(name) - 1;
        if (ioctl(gpu, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "i915") == 0)
            return;
        close(gpu);
    }
    errno = ENODEV;
    die("no i915 render node");
}

static uint32_t create(void)
{
    struct drm_i915_gem_create c = {0};

    c.size = OBJ_BYTES;
    return ioctl(gpu, DRM_IOCTL_I915_GEM_CREATE, &c) == 0 ? c.handle : 0;
}

static void gem_close(uint32_t handle)
{
    struct drm_gem_close c = {0};

    c.handle = handle;
    if (handle)
        ioctl(gpu, DRM_IOCTL_GEM_CLOSE, &c);
}

static int pin(uint32_t handle)
{
    struct drm_i915_gem_set_domain d = {0};

    d.handle = handle;
    d.read_domains = d.write_domain = I915_GEM_DOMAIN_CPU;
    return ioctl(gpu, DRM_IOCTL_I915_GEM_SET_DOMAIN, &d);
}

/** Run the empty batch of `len` bytes, 0 for its object's whole size, with
 * `handle` beside it, and wait for its end. */
static int exec(uint32_t handle, uint32_t len)
{
    struct drm_i915_gem_exec_object2 o[2];
    struct drm_i915_gem_execbuffer2 e = {0};
    struct drm_i915_gem_wait w = {0};
    int rc, err;

    memset(o, 0, sizeof(o));
    o[0].handle = handle;
    o[1].handle = batch;
    e.buffers_ptr = (uintptr_t)o;
    e.buffer_count = 2;
    e.batch_len = len;
    e.flags = I915_EXEC_RENDER;
    rc = ioctl(gpu, DRM_IOCTL_I915_GEM_EXECBUFFER2, &e);
    err = errno;
    w.bo_handle = batch;
    w.timeout_ns = 1000000000;
    if (rc == 0)
        ioctl(gpu, DRM_IOCTL_I915_GEM_WAIT, &w);
    errno = err;
    return rc;
}

/** Make the call `kind` on `handle` and count its answer. */
static void call(enum kind kind, uint32_t handle)
{
    double t = now(), took;
    int rc = kind == PIN ? pin(handle) : exec(handle, kind == EXEC_BARE ? 0 : 8), err = errno;

    took = now() - t;
    tally[kind].calls++;
    if (took > tally[kind].longest)
        tally[kind].longest = took;
    if (rc == 0)
        return;
    if (err != ENOMEM) {
        tally[kind].other++;
        tally[kind].last = err;
    } else if (tally[kind].nomem++ < 3) {
        printf("gemforce: %s: ENOMEM after %.0f ms: %lu pages free, %lu kB of swap free\n",
               names[kind], took * 1e3, field("/proc/vmstat", "nr_free_pages"),
               field("/proc/meminfo", "SwapFree"));
        fflush(stdout);
    }
}

/** Touch `bytes` of memory again and again, each page half noise. */
static void hog(size_t bytes, unsigned seed)
{
    unsigned char *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    uint64_t x = 88172645463325252ull + seed, *p;
    size_t at;
    unsigned i;
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);

    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (fd >= 0) {
        if (write(fd, "1000", 4) != 4)
            perror("gemforce: oom_score_adj");
        close(fd);
    }
    if (m == MAP_FAILED)
        die("mmap");
    for (at = 0; at < bytes; at += PAGE)
        for (p = (uint64_t *)(m + at), i = 0; i < PAGE / 16; i++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            p[i] = x;
        }
    for (;;)
        for (at = 0; at < bytes; at += PAGE)
            m[at]++;
}

int main(int argc, char **argv)
{
    unsigned long over = argc > 2 ? strtoul(argv[2], NULL, 10) : 2048, mib, kill0;
    double seconds = argc > 1 ? atof(argv[1]) : 60, end;
    static const uint32_t stop[2] = {0x05000000, 0}; /* MI_BATCH_BUFFER_END */
    struct drm_i915_gem_pwrite w = {0};
    pid_t hogs[HOGS];
    uint32_t a, b;
    int i, st, refused = 0;

    find_gpu();
    batch = create();
    held = create();
    w.handle = batch;
    w.size = sizeof(stop);
    w.data_ptr = (uintptr_t)stop;
    if (!batch || !held || ioctl(gpu, DRM_IOCTL_I915_GEM_PWRITE, &w) != 0 || pin(held) != 0 ||
        exec(held, 8) != 0 || exec(held, 0) != 0)
        die("a batch before the load");
    kill0 = field("/proc/vmstat", "oom_kill");
    mib = field("/proc/meminfo", "MemAvailable") / 1024 + over;
    printf("gemforce: load: %d processes touch %lu MiB, %lu more than is available, for %.0f s\n",
           HOGS, mib, over, seconds);
    fflush(stdout);
    for (i = 0; i < HOGS; i++)
        if ((hogs[i] = fork()) == 0)
            hog((size_t)(mib / HOGS) << 20, (unsigned)i);
    for (end = now() + seconds; now() < end; usleep(1000)) {
        a = create();
        b = create();
        if (a)
            call(PIN, a);
        if (b)
            call(EXEC_NEW, b);
        call(EXEC_HELD, held);
        call(EXEC_BARE, held);
        gem_close(a);
        gem_close(b);
    }
    printf("gemforce: end: %lu pages free, %lu of %lu kB of swap free, %lu ended for memory\n",
           field("/proc/vmstat", "nr_free_pages"), field("/proc/meminfo", "SwapFree"),
           field("/proc/meminfo", "SwapTotal"), field("/proc/vmstat", "oom_kill") - kill0);
    for (i = 0; i < HOGS; i++) {
        kill(hogs[i], SIGKILL);
        waitpid(hogs[i], &st, 0);
    }
    for (i = 0; i < KINDS; i++) {
        printf("gemforce: %s: %lu calls, %lu ENOMEM, %lu other (%s), the longest %.0f ms\n", names[i],
               tally[i].calls, tally[i].nomem, tally[i].other,
               tally[i].other ? strerror(tally[i].last) : "none", tally[i].longest * 1e3);
        refused |= tally[i].nomem + tally[i].other != 0;
    }
    printf("gemforce: result: %s\n", refused ? "FAIL: a call was refused" : "PASS");
    return refused;
}
