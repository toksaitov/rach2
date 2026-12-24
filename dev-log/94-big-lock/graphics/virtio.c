/* virtio.c: the races of virtio-gpu's own state, each for a few seconds, as
 * process 1: resource ids, contexts and their attachments, one buffer shared
 * by the threads of one file, submissions with fences, flips, and at the end
 * the device's reset under all of them. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/virtgpu_drm.h>

#define T      6
#define X(cmd) (ioctl cmd)
static char card[32], node[32], vgem[32], reset[64], attach[64];
static int virgl;

/* The time in seconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static volatile int quit, gone; /* `gone`: the reset may have come, so errors are right */
static volatile long tries, wrong, late;
static double secs = 3;
static volatile unsigned char live[65537];

/* Count an error, or, once the device is reset, an answer that is right then. */
static void bad(const char *w)
{
    if (!gone) {
        if (__sync_fetch_and_add(&wrong, 1) < 5)
            printf("vg: %s: %s\n", w, strerror(errno));
    } else
        __sync_fetch_and_add(&late, 1);
}

/* Print the line of one race: whether it went wrong. */
static int say(const char *what)
{
    printf("ROW %-9s tries %ld wrong %ld after %ld\n", what, tries, wrong, late);
    return wrong != 0;
}

/* Give up, with the reason, and end the guest. */
static void die(const char *w)
{
    printf("vg: %s: %s\n", w, strerror(errno));
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    exit(1);
}

/* Find the card, its render node and its files in debugfs. */
static void find(void)
{
    int i, fd, v3;
    char path[32], name[32];
    struct drm_version v;
    struct drm_virtgpu_getparam p;
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        fd = open(path, O_RDWR);
        if (fd < 0)
            continue;
        memset(&v, 0, sizeof v);
        memset(name, 0, sizeof name);
        v.name = name;
        v.name_len = 31;
        ioctl(fd, DRM_IOCTL_VERSION, &v);
        if (!strcmp(name, "vgem"))
            strcpy(vgem, path);
        if (!strcmp(name, "virtio_gpu")) {
            strcpy(card, path);
            snprintf(node, sizeof node, "/dev/dri/renderD%d", 128 + i);
            snprintf(reset, sizeof reset, "/sys/kernel/debug/dri/%d/virtio_gpu_reset", i);
            snprintf(attach, sizeof attach, "/sys/kernel/debug/dri/%d/virtio_gpu_attachments", i);
            p.param = VIRTGPU_PARAM_3D_FEATURES;
            p.value = (uintptr_t)&v3;
            if (!ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p))
                virgl = v3;
        }
        close(fd);
    }
    if (!card[0])
        die("no virtio-gpu");
    printf("vg: %s, virgl %d\n", card, virgl);
}

/* A small texture: its handle, or 0, and its resource's id in `*res`. */
static uint32_t texture(int fd, uint32_t *res, uint32_t bytes)
{
    struct drm_virtgpu_resource_create a;
    memset(&a, 0, sizeof a);
    a.target = 2;
    a.format = 1;
    a.bind = 2;
    a.width = 4;
    a.height = 4;
    a.depth = a.array_size = 1;
    a.size = bytes;
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &a))
        return 0;
    *res = a.res_handle;
    return a.bo_handle;
}

/* Close a handle. */
static void closeh(int fd, uint32_t h)
{
    struct drm_gem_close c;
    c.handle = h;
    c.pad = 0;
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* Copy a texture to the host, or from it. */
static int transfer(int fd, uint32_t h, int from)
{
    struct drm_virtgpu_3d_transfer_to_host a;
    memset(&a, 0, sizeof a);
    a.bo_handle = h;
    a.box.w = a.box.h = 4;
    a.box.d = 1;
    return ioctl(
        fd, from ? DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST : DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &a);
}

/* Wait until the host is done with a buffer. */
static int waitfor(int fd, uint32_t h)
{
    struct drm_virtgpu_3d_wait a;
    a.handle = h;
    a.flags = 0;
    return ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &a);
}

/* Submit an empty stream that names `h`: its fence with `out`, 0, or -1. */
static int exec_(int fd, uint32_t h, int out, int in)
{
    struct drm_virtgpu_execbuffer a;
    memset(&a, 0, sizeof a);
    a.bo_handles = (uintptr_t)&h;
    a.num_bo_handles = h != 0;
    if (out)
        a.flags |= VIRTGPU_EXECBUF_FENCE_FD_OUT;
    if (in >= 0) {
        a.flags |= VIRTGPU_EXECBUF_FENCE_FD_IN;
        a.fence_fd = in;
    }
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &a))
        return -1;
    return out ? a.fence_fd : 0;
}

/* Map a buffer's first page. */
static uint32_t *map(int fd, uint32_t h)
{
    struct drm_virtgpu_map m;
    void *p;
    memset(&m, 0, sizeof m);
    m.handle = h;
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &m))
        return NULL;
    p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    return p == MAP_FAILED ? NULL : p;
}

/* Run `fn` in `n` threads for `s` seconds. */
static void with(int n, void *(*fn)(void *), double s)
{
    pthread_t t[16];
    int i;
    double e = now() + s;
    quit = 0;
    tries = wrong = late = 0;
    for (i = 0; i < n; i++)
        pthread_create(&t[i], NULL, fn, (void *)(intptr_t)i);
    while (now() < e)
        usleep(20000);
    quit = 1;
    for (i = 0; i < n; i++)
        pthread_join(t[i], NULL);
}

/* A resource id has one live resource, a buffer its own bytes, and the host's copy is what was
 * sent. */
static int shared_fd;
static void *ids(void *a)
{
    unsigned k = (unsigned)(intptr_t)a * 1000003u;
    int own = open(node, O_RDWR | O_CLOEXEC);
    while (!quit) {
        uint32_t res = 0, h, i, *p;
        int fd = k & 1 ? own : shared_fd;
        k++;
        if (fd < 0 || !(h = texture(fd, &res, 4096))) {
            bad("create");
            if (gone) {
                usleep(1000);
            }
            continue;
        }
        if (res > 65536 || __sync_lock_test_and_set(&live[res], 1)) {
            errno = 0;
            bad("one resource id for two");
        }
        p = map(fd, h);
        if (!p)
            bad("map");
        else {
            for (i = 0; i < 16; i++)
                p[i] = res * 65537u + i;
            if (transfer(fd, h, 0))
                bad("to host");
            else if (waitfor(fd, h))
                bad("wait");
            else if (virgl && !gone) {
                for (i = 0; i < 16; i++)
                    p[i] = 0;
                if (transfer(fd, h, 1) || waitfor(fd, h))
                    bad("from host");
                else
                    for (i = 0; i < 16; i++)
                        if (p[i] != res * 65537u + i && !gone) {
                            errno = 0;
                            bad("another buffer's bytes");
                            break;
                        }
            }
            munmap(p, 4096);
        }
        live[res & 65535] = 0;
        closeh(fd, h);
        __sync_fetch_and_add(&tries, 1);
    }
    if (own >= 0)
        close(own);
    return NULL;
}

/* Files opened and closed at once, each with a buffer attached to its context: no two contexts of
 * one id. */
static void *contexts(void *a)
{
    static char text[T][65536];
    int me = (int)(intptr_t)a;
    char *b = text[me];
    while (!quit) {
        uint32_t res = 0, h;
        int fd = open(node, O_RDWR | O_CLOEXEC), f;
        long n = 0, m;
        unsigned c, r, hits = 0, ctx = 0;
        char *s;
        if (fd < 0 || !(h = texture(fd, &res, 4096)) || exec_(fd, h, 0, -1)) {
            bad("context");
            if (fd >= 0)
                close(fd);
            if (gone)
                usleep(1000);
            continue;
        }
        if (!gone && (f = open(attach, O_RDONLY)) >= 0) {
            while ((m = read(f, b + n, 65535 - n)) > 0)
                n += m;
            close(f);
            b[n] = 0;
            for (s = b; s && sscanf(s, "%u %u", &c, &r) == 2;
                 s = strchr(s, '\n'), s = s ? s + 1 : 0)
                if (r == res) {
                    hits++;
                    ctx = c;
                }
            if (hits != 1) {
                errno = 0;
                bad("not attached once");
            }
            for (s = b, hits = 0; s && sscanf(s, "%u %u", &c, &r) == 2;
                 s = strchr(s, '\n'), s = s ? s + 1 : 0)
                hits += c == ctx;
            if (hits > 1) {
                errno = 0;
                bad("one context id for two");
            }
        }
        close(fd);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* One buffer opened, used and closed by all threads of one file: it is attached whenever a command
 * names it. The host's refusals are counted from the log. */
static uint32_t flinked;
static int mfd;
static void *attaches(void *a)
{
    (void)a;
    while (!quit) {
        struct drm_gem_open o;
        memset(&o, 0, sizeof o);
        o.name = flinked;
        if (ioctl(mfd, DRM_IOCTL_GEM_OPEN, &o)) {
            bad("open");
            if (gone)
                usleep(1000);
            continue;
        }
        if (transfer(mfd, o.handle, 1) && errno != ENOENT)
            bad("transfer");
        closeh(mfd, o.handle);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* Submissions, each with a fence the next waits for, from all threads at once. */
static void *submits(void *a)
{
    int fd = open(node, O_RDWR | O_CLOEXEC), f = -1, g, k = (int)(intptr_t)a;
    uint32_t res, h = texture(fd, &res, 4096);
    struct drm_virtgpu_get_caps c;
    unsigned char caps[64], first[64];
    int have = 0;
    while (!quit) {
        g = exec_(k & 1 ? fd : shared_fd, k & 1 ? h : 0, 1, f);
        if (f >= 0)
            close(f);
        f = g;
        if (g < 0) {
            bad("submit");
            if (gone)
                usleep(1000);
        }
        if (g >= 0 && k++ % 8 == 0) {
            struct pollfd q;
            q.fd = g;
            q.events = POLLIN;
            if (poll(&q, 1, 3000) != 1) {
                errno = ETIMEDOUT;
                bad("fence");
            }
        }
        memset(&c, 0, sizeof c);
        c.cap_set_id = 1;
        c.addr = (uintptr_t)caps;
        c.size = sizeof caps;
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c))
            bad("caps");
        else if (!have) {
            memcpy(first, caps, 64);
            have = 1;
        } else if (memcmp(first, caps, 64)) {
            errno = 0;
            bad("other caps");
        }
        __sync_fetch_and_add(&tries, 1);
    }
    if (f >= 0)
        close(f);
    close(fd);
    return NULL;
}

/* Pictures shown and thrown away, by dumb buffers. */
static void *flips(void *a)
{
    int fd = mfd;
    struct drm_mode_card_res r;
    uint32_t crtc[4], conn[4], enc[4], fbs[4];
    struct drm_mode_get_connector c;
    static struct drm_mode_modeinfo modes[64];
    (void)a;
    memset(&r, 0, sizeof r);
    r.crtc_id_ptr = (uintptr_t)crtc;
    r.connector_id_ptr = (uintptr_t)conn;
    r.encoder_id_ptr = (uintptr_t)enc;
    r.fb_id_ptr = (uintptr_t)fbs;
    r.count_crtcs = r.count_connectors = r.count_encoders = r.count_fbs = 4;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r)) {
        bad("resources");
        return NULL;
    }
    while (!quit) {
        struct drm_mode_create_dumb d;
        struct drm_mode_fb_cmd2 f;
        struct drm_mode_crtc cr;
        struct drm_mode_map_dumb m;
        void *p;
        memset(&c, 0, sizeof c);
        c.connector_id = conn[0];
        c.modes_ptr = (uintptr_t)modes;
        c.count_modes = 64;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            bad("connector");
            usleep(1000);
            continue;
        }
        memset(&d, 0, sizeof d);
        d.width = modes[0].hdisplay;
        d.height = modes[0].vdisplay;
        d.bpp = 32;
        if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d)) {
            bad("dumb");
            usleep(1000);
            continue;
        }
        m.handle = d.handle;
        m.pad = 0;
        if (!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) &&
            (p = mmap(NULL, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset)) !=
                MAP_FAILED) {
            memset(p, 0x40, 65536);
            munmap(p, d.size);
        }
        memset(&f, 0, sizeof f);
        f.width = d.width;
        f.height = d.height;
        f.pixel_format = 0x34325258;
        f.handles[0] = d.handle;
        f.pitches[0] = d.pitch;
        if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f))
            bad("fb");
        else {
            memset(&cr, 0, sizeof cr);
            cr.crtc_id = crtc[0];
            cr.fb_id = f.fb_id;
            cr.set_connectors_ptr = (uintptr_t)conn;
            cr.count_connectors = 1;
            cr.mode = modes[0];
            cr.mode_valid = 1;
            if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &cr))
                bad("setcrtc");
            ioctl(fd, DRM_IOCTL_MODE_RMFB, &f.fb_id);
        }
        closeh(fd, d.handle);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* The displays asked for their modes while the device is reset and asked again what it shows. */
static int modes0;

/* The number of the display's modes, or -1. */
static int modes_of(int fd)
{
    struct drm_mode_card_res r;
    uint32_t crtc[4], conn[4], enc[4], fbs[4];
    struct drm_mode_get_connector c;
    memset(&r, 0, sizeof r);
    r.crtc_id_ptr = (uintptr_t)crtc;
    r.connector_id_ptr = (uintptr_t)conn;
    r.encoder_id_ptr = (uintptr_t)enc;
    r.fb_id_ptr = (uintptr_t)fbs;
    r.count_crtcs = r.count_connectors = r.count_encoders = r.count_fbs = 4;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r))
        return -1;
    memset(&c, 0, sizeof c);
    c.connector_id = conn[0];
    return ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) ? -1 : (int)c.count_modes;
}

static long seen[512];
static void *displays(void *a)
{
    int m, last = modes0;
    (void)a;
    while (!quit) {
        m = modes_of(mfd);
        if (m >= 0 && m < 512)
            __sync_fetch_and_add(&seen[m], 1);
        if (m > 30) {
            errno = 0;
            bad("modes of a display without an EDID");
            usleep(1000);
        }
        if (m != last && last >= 0)
            last = m;
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* Everything at once, and the reset half way. */
static void *all(void *a)
{
    int i = (int)(intptr_t)a;
    switch (i) {
    case 0:
    case 1:
        return ids(a);
    case 2:
    case 3:
        return contexts(a);
    case 4:
        return flips(a);
    case 5:
        return submits(a);
    case 6:
        return attaches(a);
    default: {
        int f;
        usleep(1500000);
        gone = 1;
        f = open(reset, O_WRONLY);
        if (f < 0 || write(f, "1", 1) != 1) {
            gone = 0;
            bad("reset");
            gone = 1;
        }
        if (f >= 0)
            close(f);
        return NULL;
    }
    }
}

/* The commands the host refused, by the kernel's log. */
static long errors(void)
{
    static char b[1 << 20];
    long n = klogctl(3, b, sizeof b - 1), k = 0;
    char *s;
    if (n < 0)
        return -1;
    b[n] = 0;
    for (s = b; (s = strstr(s, "virtio_gpu: command 0x")); s++)
        k++;
    return k;
}

/* Print the lines of a file that hold `what`. */
static void lines(const char *path, const char *what)
{
    char b[8192], *s, *e;
    int f = open(path, O_RDONLY);
    long n = 0, m;
    if (f < 0)
        return;
    while (n < 8191 && (m = read(f, b + n, 8191 - n)) > 0)
        n += m;
    close(f);
    b[n] = 0;
    for (s = b; *s; s = e + 1) {
        e = strchr(s, '\n');
        if (!e)
            break;
        *e = 0;
        if (!what[0] || strstr(s, what))
            printf("  %s\n", s);
    }
}

static char cmdline[2048];

/* `only=` names the rows to run, all without it. */
static int want(const char *row)
{
    char *o = strstr(cmdline, "only="), *e, *f;
    size_t n = strlen(row);
    if (!o)
        return 1;
    e = o + strcspn(o, " \n");
    for (f = o + 5; f < e; f += strcspn(f, ", \n") + 1)
        if (!strncmp(f, row, n) && strchr(", \n", f[n]))
            return 1;
    return 0;
}

/* Run the races one after the other, the reset last, then print what the lock checker reported. */
int main(void)
{
    int wrongs = 0;
    struct drm_gem_flink fl;
    uint32_t res, h;
    long before, i;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    find();
    lines("/proc/stat", "virtio_gpu");
    lines("/proc/meminfo", "MemFree");
    shared_fd = open(node, O_RDWR | O_CLOEXEC);
    if (shared_fd < 0)
        die("render node");
    mfd = open(card, O_RDWR | O_CLOEXEC);
    if (mfd < 0 || (ioctl(mfd, DRM_IOCTL_SET_MASTER, 0) && errno != EINVAL))
        die("master");
    {
        int c = open("/proc/cmdline", O_RDONLY);
        read(c, cmdline, sizeof cmdline - 1);
        close(c);
    }
    if (want("ids")) {
        with(T, ids, secs);
        wrongs |= say("ids");
    }
    if (want("flips")) {
        with(1, flips, 1);
        wrongs |= say("flips");
    }
    if (strstr(cmdline, "displays")) {
        modes0 = modes_of(mfd);
        printf("vg: %d modes\n", modes0);
        printf("vg: sizes begin\n");
        with(3, displays, 5);
        wrongs |= say("displays");
        {
            int k;
            for (k = 0; k < 512; k++)
                if (seen[k])
                    printf("vg: %ld times %d modes\n", seen[k], k);
        }
    }
    if (virgl) {
        if (want("contexts")) {
            with(T, contexts, secs);
            wrongs |= say("contexts");
        }
        {
            uint32_t h2 = texture(mfd, &res, 4096);
            if (!h2 || exec_(mfd, h2, 0, -1))
                die("shared");
            fl.handle = h2;
            if (ioctl(mfd, DRM_IOCTL_GEM_FLINK, &fl))
                die("flink");
            flinked = fl.name;
        }
        if (want("attaches")) {
            before = errors();
            with(T, attaches, secs);
            wrongs |= say("attaches");
            i = errors();
            printf("ROW attaches  the host's refusals %ld\n", i - before);
            wrongs |= i != before;
        }
        if (want("submits")) {
            with(T, submits, secs);
            wrongs |= say("submits");
        }
        if (want("reset")) {
            with(8, all, 3);
            wrongs |= say("reset");
        }
    }
    close(shared_fd);
    close(mfd);
    usleep(300000);
    lines("/proc/stat", "virtio_gpu");
    lines("/proc/meminfo", "MemFree");
    usleep(2000000);
    lines("/proc/lockdep_stats", "reports");
    printf("vg: %s\n", wrongs ? "WRONG" : "OK");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
