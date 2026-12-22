/* pattern.c: a Wayland window whose every pixel is known, for pictures of the
 * screen that proof.py compares. Four times a second it draws a new buffer: the
 * blitter fills it cell by cell, and the compositor samples it as a dma-buf;
 * with -s the processor draws it into shared memory instead, and with -w every
 * second frame has a magenta line one pixel high through it. Every 8 s the
 * window changes its size, and at every third change it is maximized or put
 * back, which moves it too.
 *
 * Usage: pattern [-s] [-w] SECONDS, with XDG_RUNTIME_DIR and WAYLAND_DISPLAY
 * set.
 *
 * A cell is 32 pixels square. The first row begins with the eight colors of
 * MAGIC and the frame's number, the second with the width and the height in
 * cells, each a byte from its low bit, white for 1 and black for 0. Every other
 * cell has the color `shade` gives, a new one every 16 frames, since a video
 * in which all of them change at once shows none of them well. What is left at
 * the right and at the bottom is grey. It speaks the protocol by itself, so that
 * a static binary runs on any system. Its last line counts the frames and the
 * refused calls. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/i915_drm.h>

#define CELL 32u
#define MOST 4096u /* cells in a window */
static const uint32_t palette[8] = {0xe02020, 0x20c020, 0x2020e0, 0xf0f0f0, 0x101010, 0xe0c020, 0xc020c0, 0x20c0c0};
static const unsigned char magic[8] = {0, 1, 2, 3, 4, 0, 2, 1};

enum { DISPLAY = 1, REGISTRY, COMPOSITOR, SHM, WM, DMABUF, SURFACE, XSURFACE, TOPLEVEL, KINDS };
static int wl, gpu = -1;
/* The number of each object above, 0 for one there is not. A new number must
 * follow the last, or be one the compositor gave back. */
static uint32_t obj[KINDS] = {0, 1, 2}, next_id = 3, freed[256], nfreed, handle_of[1 << 16];
static uint32_t width = 640, height = 448, want_w, want_h, configured;
static unsigned long frames, refused, pending;
static int spoil;

static void die(const char *what) { perror(what); exit(2); }

static double now(void)
{
    struct timespec s;
    clock_gettime(CLOCK_MONOTONIC, &s);
    return (double)s.tv_sec + (double)s.tv_nsec / 1e9;
}

/* One request: its arguments as words, and a descriptor or -1. */
static void ask(uint32_t object, uint32_t op, const void *args, uint32_t bytes, int fd)
{
    uint32_t m[128];
    char room[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec v = {m, 8 + bytes};
    struct msghdr h = {0};

    m[0] = object, m[1] = (8 + bytes) << 16 | op;
    if (bytes) memcpy(m + 2, args, bytes);
    h.msg_iov = &v, h.msg_iovlen = 1;
    if (fd >= 0) {
        struct cmsghdr *c;
        h.msg_control = room, h.msg_controllen = sizeof(room);
        c = CMSG_FIRSTHDR(&h);
        c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    if (sendmsg(wl, &h, MSG_NOSIGNAL) != (ssize_t)v.iov_len) die("pattern: the compositor is gone");
}

static void ask1(uint32_t object, uint32_t op, uint32_t a) { ask(object, op, &a, 4, -1); }

/* A new object's number: one the compositor gave back, or the next. */
static uint32_t id(void) { return nfreed ? freed[--nfreed] : next_id++; }

static uint32_t text(uint32_t *to, const char *s)
{
    uint32_t n = (uint32_t)strlen(s) + 1;
    to[0] = n, to[n / 4 + 1] = 0, to[(n + 3) / 4] = 0;
    memcpy(to + 1, s, n);
    return 1 + (n + 3) / 4;
}

static void bind_to(uint32_t name, const char *iface, uint32_t version, int kind)
{
    uint32_t a[32], n = 0;
    a[n++] = name;
    n += text(a + n, iface);
    a[n++] = version, a[n++] = obj[kind] = id();
    ask(REGISTRY, 0, a, n * 4, -1);
}

static int call(const char *what, unsigned long req, void *arg)
{
    int rc;
    while ((rc = ioctl(gpu, req, arg) == 0 ? 0 : errno) == EINTR || rc == EAGAIN) {}
    if (rc != 0 && refused++ < 10) printf("pattern: %s: %s\n", what, strerror(rc)), fflush(stdout);
    return rc;
}

static void event(uint32_t object, uint32_t op, const uint32_t *a)
{
    if (object == DISPLAY && op == 0) {
        fprintf(stderr, "pattern: protocol error on %u: %s\n", a[0], (const char *)(a + 3));
        exit(2);
    } else if (object == DISPLAY && op == 1) {
        if (nfreed < 256) freed[nfreed++] = a[0];
    } else if (object == REGISTRY && op == 0) {
        const char *s = (const char *)(a + 2);
        uint32_t version = a[2 + (a[1] + 3) / 4];
        if (!strcmp(s, "wl_compositor")) bind_to(a[0], s, 4, COMPOSITOR);
        if (!strcmp(s, "wl_shm")) bind_to(a[0], s, 1, SHM);
        if (!strcmp(s, "xdg_wm_base")) bind_to(a[0], s, 1, WM);
        if (!strcmp(s, "zwp_linux_dmabuf_v1") && version >= 3) bind_to(a[0], s, 3, DMABUF);
    } else if (object == obj[WM] && op == 0) {
        ask1(obj[WM], 3, a[0]);
    } else if (object == obj[XSURFACE] && op == 0) {
        ask1(obj[XSURFACE], 4, a[0]), configured = 1;
    } else if (object == obj[TOPLEVEL] && op == 0) {
        want_w = a[0], want_h = a[1];
    } else if (object == obj[TOPLEVEL] && op == 1) {
        exit(0);
    } else if (op == 0 && object < 1 << 16 && handle_of[object]) {
        struct drm_gem_close c = {0}; /* released: the buffer and its memory go */
        c.handle = handle_of[object];
        if (gpu >= 0) call("close", DRM_IOCTL_GEM_CLOSE, &c);
        handle_of[object] = 0, pending--;
        ask(object, 0, NULL, 0, -1);
    }
}

/* Serve the compositor until `until`, or until the window has its first size. */
static void serve(double until)
{
    static uint32_t in[16384];
    static size_t held;
    struct pollfd p = {wl, POLLIN, 0};
    double left;

    while ((left = until - now()) > 0) {
        ssize_t n;
        size_t at = 0;
        if (poll(&p, 1, (int)(left * 1e3) + 1) <= 0) return;
        if ((n = recv(wl, (char *)in + held, sizeof(in) - held, 0)) <= 0) die("pattern: the compositor is gone");
        held += (size_t)n;
        while (held - at >= 8 && held - at >= in[at / 4 + 1] >> 16) {
            uint32_t *m = in + at / 4;
            at += m[1] >> 16;
            event(m[0], m[1] & 0xffff, m + 2);
        }
        memmove(in, (char *)in + at, held -= at);
    }
}

/* The color of cell (x, y) of frame `n` in a window of w by h cells. */
static uint32_t shade(uint32_t x, uint32_t y, uint32_t n, uint32_t w, uint32_t h)
{
    uint32_t v;
    if (y == 0 && x < 8) return palette[magic[x]];
    if (y == 0 && x < 16) return palette[n >> (x - 8) & 1 ? 3 : 4];
    if (y == 1 && x < 16) return palette[(x < 8 ? w : h) >> (x & 7) & 1 ? 3 : 4];
    v = (x * 73856093u ^ y * 19349663u ^ ((n & 255u) >> 4) * 83492791u) * 2654435761u;
    return palette[v >> 29];
}

static uint32_t fill(uint32_t *b, struct drm_i915_gem_relocation_entry *r, uint32_t at, uint32_t to,
                     const uint32_t box[4], uint32_t stride, uint32_t color)
{
    b[0] = 2u << 29 | 0x50u << 22 | 3u << 20 | 4u; /* XY_COLOR_BLT */
    b[1] = 3u << 24 | 0xf0u << 16 | stride;
    b[2] = box[1] << 16 | box[0];
    b[3] = box[3] << 16 | box[2];
    b[4] = 0;
    b[5] = color;
    memset(r, 0, sizeof(*r));
    r->offset = (at + 4) * 4, r->target_handle = to, r->presumed_offset = ~0ull;
    r->read_domains = r->write_domain = I915_GEM_DOMAIN_RENDER;
    return 6;
}

/* A buffer of frame `n` as a wl_buffer, or 0 when a call was refused. */
static uint32_t buffer(uint32_t n)
{
    static uint32_t batch[(MOST + 2) * 6 + 2];
    static struct drm_i915_gem_relocation_entry reloc[MOST + 2];
    uint32_t stride = (width * 4 + 63) & ~63u, size = stride * height, cw = width / CELL, ch = height / CELL;
    uint32_t x, y, k = 0, len = 0, as, handle = 1;
    const uint32_t all[4] = {0, 0, width, height};
    int fd = -1;

    if (cw * ch > MOST) die("pattern: too many cells");
    if (gpu >= 0) {
        struct drm_i915_gem_create c = {0}, t = {0};
        struct drm_i915_gem_pwrite w = {0};
        struct drm_i915_gem_exec_object2 o[2];
        struct drm_i915_gem_execbuffer2 e = {0};
        struct drm_prime_handle ph = {0};
        struct drm_gem_close gone = {0};
        int bad;

        /* Mesa may round the rows of a buffer it imports up. */
        c.size = (stride * ((height + 31) & ~31u) + 4095) & ~4095u;
        if (call("create", DRM_IOCTL_I915_GEM_CREATE, &c)) return 0;
        len += fill(batch, reloc, 0, c.handle, all, stride, 0x808080), k++;
        for (y = 0; y < ch; y++)
            for (x = 0; x < cw; x++) {
                const uint32_t box[4] = {x * CELL, y * CELL, (x + 1) * CELL, (y + 1) * CELL};
                len += fill(batch + len, reloc + k, len, c.handle, box, stride, shade(x, y, n, cw, ch)), k++;
            }
        if (spoil && n % 2) {
            const uint32_t box[4] = {0, height / 2 + 8, width, height / 2 + 9};
            len += fill(batch + len, reloc + k, len, c.handle, box, stride, 0xff00ff), k++;
        }
        batch[len++] = 0x05000000; /* MI_BATCH_BUFFER_END */
        batch[len] = 0, len += len & 1;
        t.size = (len * 4 + 4095) & ~4095u;
        bad = call("create", DRM_IOCTL_I915_GEM_CREATE, &t);
        if (!bad) {
            w.handle = t.handle, w.size = len * 4, w.data_ptr = (uintptr_t)batch;
            memset(o, 0, sizeof(o));
            o[0].handle = c.handle;
            o[1].handle = t.handle, o[1].relocation_count = k, o[1].relocs_ptr = (uintptr_t)reloc;
            e.buffers_ptr = (uintptr_t)o, e.buffer_count = 2, e.flags = I915_EXEC_BLT, e.batch_len = len * 4;
            ph.handle = c.handle, ph.flags = DRM_CLOEXEC;
            bad = call("pwrite", DRM_IOCTL_I915_GEM_PWRITE, &w) || call("execbuffer2", DRM_IOCTL_I915_GEM_EXECBUFFER2, &e) ||
                  call("export", DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph);
            gone.handle = t.handle;
            call("close", DRM_IOCTL_GEM_CLOSE, &gone);
        }
        if (bad) {
            gone.handle = c.handle;
            call("close", DRM_IOCTL_GEM_CLOSE, &gone);
            return 0;
        }
        fd = ph.fd, handle = c.handle;
    } else {
        uint32_t *p;
        if ((fd = memfd_create("pattern", MFD_CLOEXEC)) < 0 || ftruncate(fd, size) != 0) die("pattern: memfd");
        if ((p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) die("pattern: mmap");
        for (y = 0; y < height; y++)
            for (x = 0; x < width; x++)
                p[y * (stride / 4) + x] = x / CELL < cw && y / CELL < ch ? shade(x / CELL, y / CELL, n, cw, ch) : 0x808080;
        for (x = 0; spoil && n % 2 && x < width; x++) p[(height / 2 + 8) * (stride / 4) + x] = 0xff00ff;
        munmap(p, size);
    }
    if (gpu >= 0) {
        uint32_t params = id(), add[5] = {0, 0, stride, 0, 0}, make[5];
        ask1(obj[DMABUF], 1, params);
        ask(params, 1, add, sizeof(add), fd);
        as = id();
        make[0] = as, make[1] = width, make[2] = height, make[3] = 0x34325258 /* XR24 */, make[4] = 0;
        ask(params, 3, make, sizeof(make), -1);
        ask(params, 0, NULL, 0, -1);
    } else {
        uint32_t pool = id(), open_[2] = {pool, size}, make[6];
        ask(obj[SHM], 0, open_, sizeof(open_), fd);
        as = id();
        make[0] = as, make[1] = 0, make[2] = width, make[3] = height, make[4] = stride, make[5] = 1 /* XRGB8888 */;
        ask(pool, 0, make, sizeof(make), -1);
        ask(pool, 1, NULL, 0, -1);
    }
    close(fd);
    if (as >= 1 << 16) die("pattern: too many objects");
    handle_of[as] = handle, pending++;
    return as;
}

static void show(uint32_t n)
{
    uint32_t b = buffer(n), at[3] = {b, 0, 0}, box[4] = {0, 0, width, height};
    if (!b) return;
    ask(obj[SURFACE], 1, at, sizeof(at), -1);
    ask(obj[SURFACE], 9, box, sizeof(box), -1);
    ask(obj[SURFACE], 6, NULL, 0, -1);
    frames++;
}

int main(int argc, char **argv)
{
    static const uint32_t sizes[4][2] = {{640, 448}, {960, 576}, {544, 352}, {800, 512}};
    int shm = 0, i;
    double end, turn;
    uint32_t n = 0, a[32], step = 0, large = 0;
    struct sockaddr_un to = {AF_UNIX, ""};
    const char *dir = getenv("XDG_RUNTIME_DIR"), *name = getenv("WAYLAND_DISPLAY");

    for (; argc > 2; argc--, argv++) {
        if (!strcmp(argv[1], "-s")) shm = 1;
        else if (!strcmp(argv[1], "-w")) spoil = 1;
        else argc = 0;
    }
    if (argc != 2 || !dir) { fputs("usage: pattern [-s] [-w] SECONDS\n", stderr); return 2; }
    end = now() + atof(argv[1]);
    name = name ? name : "wayland-0";
    snprintf(to.sun_path, sizeof(to.sun_path), "%s%s%s", *name == '/' ? "" : dir, *name == '/' ? "" : "/", name);
    if ((wl = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 || connect(wl, (void *)&to, sizeof(to)) != 0)
        die("pattern: the compositor's socket");
    for (i = 128; !shm && i < 138 && gpu < 0; i++) {
        struct drm_version v = {0};
        char path[32], driver[8] = "";
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        if ((gpu = open(path, O_RDWR | O_CLOEXEC)) < 0) continue;
        v.name = driver, v.name_len = sizeof(driver) - 1;
        if (ioctl(gpu, DRM_IOCTL_VERSION, &v) != 0 || strcmp(driver, "i915") != 0) close(gpu), gpu = -1;
    }
    if (!shm && gpu < 0) { fputs("pattern: no i915 render node\n", stderr); return 2; }
    ask1(DISPLAY, 1, REGISTRY);
    serve(now() + 1);
    if (!obj[COMPOSITOR] || !obj[WM] || !obj[shm ? SHM : DMABUF]) { fputs("pattern: the compositor lacks a protocol\n", stderr); return 2; }
    ask1(obj[COMPOSITOR], 0, obj[SURFACE] = id());
    a[0] = obj[XSURFACE] = id(), a[1] = obj[SURFACE];
    ask(obj[WM], 2, a, 8, -1);
    ask1(obj[XSURFACE], 1, obj[TOPLEVEL] = id());
    ask(obj[TOPLEVEL], 2, a, text(a, "pattern") * 4, -1);
    ask(obj[TOPLEVEL], 3, a, text(a, "pattern") * 4, -1);
    ask(obj[SURFACE], 6, NULL, 0, -1);
    while (!configured) serve(now() + 0.05);
    for (turn = now() + 8; now() < end; n++) {
        if (now() >= turn) {
            turn += 8, step++;
            if (step % 3 == 1) {
                ask(obj[TOPLEVEL], 9, NULL, 0, -1), large = 1;
                serve(now() + 0.2);
            } else {
                if (large) ask(obj[TOPLEVEL], 10, NULL, 0, -1), large = 0, serve(now() + 0.2);
                want_w = sizes[step % 4][0], want_h = sizes[step % 4][1];
            }
        }
        if (want_w >= 512 && want_h >= 96) width = want_w, height = want_h;
        show(n);
        serve(now() + 0.25);
    }
    printf("pattern: %lu frames drawn by the %s, %lu changes of size, %lu calls refused\n", frames,
           shm ? "processor" : "GPU", (unsigned long)step, refused);
    return refused != 0;
}
