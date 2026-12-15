/*
 * memory.c: a desktop drawn in memory, as a source of frames for the RDP
 * server, for whatever draws there and for the tests.
 */

#define _GNU_SOURCE /* memfd_create */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>

#include "capture.h"

/* The largest side a memory desktop takes: RDP's own limit. */
#define MEM_MAX_SIDE   8192
/* The moving band of the test pattern, and its step a frame. */
#define MEM_BAND       32
#define MEM_STEP       8
/* The largest pointer image kept. */
#define MEM_CURSOR_MAX 256

/**
 * One buffer of pixels in shared memory, so that another process may map the
 * frame it is lent.
 */
struct mem_buffer {
    int fd;
    uint8_t *pixels;
    size_t size;
};

/** The changed area waiting for the next frame. */
struct mem_damage {
    int full;
    int n;
    struct rdp_rect rect[RDP_CAPTURE_MAX_RECTS];
};

struct mem_capture {
    struct rdp_capture base;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    struct mem_buffer canvas; /* what the drawer draws */
    struct mem_buffer front;  /* what the last frame lent showed */
    int epfd;                 /* the descriptor get_fd() gives */
    int evfd;                 /* wakes the poller after a change */
    int timerfd;              /* the test pattern's clock, or -1 */
    uint64_t tick;            /* test pattern frames drawn */
    int requested;            /* a request() waits for a change */
    int resized;              /* the next frame has a new size */
    int lent;                 /* a frame is out */
    uint64_t seq;
    struct mem_damage damage;
    struct mem_damage lent_damage; /* the lent frame's, for an unsent release */
    struct rdp_cursor cursor;
    int cursor_changed;
    uint32_t cursor_argb[MEM_CURSOR_MAX * MEM_CURSOR_MAX];
};

/** The clock frames are stamped with. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/** Make `b` a zeroed shared buffer of `size` bytes. Returns 0 or -errno. */
static int buffer_alloc(struct mem_buffer *b, size_t size)
{
    b->fd = memfd_create("rdp-memory", MFD_CLOEXEC);
    if (b->fd < 0)
        return -errno;
    if (ftruncate(b->fd, (off_t)size) < 0) {
        int err = -errno;

        close(b->fd);
        b->fd = -1;
        return err;
    }
    b->pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (b->pixels == MAP_FAILED) {
        int err = -errno;

        close(b->fd);
        b->fd = -1;
        b->pixels = NULL;
        return err;
    }
    b->size = size;
    return 0;
}

/** Unmap and close a buffer; one never allocated is left as it is. */
static void buffer_free(struct mem_buffer *b)
{
    if (b->pixels)
        munmap(b->pixels, b->size);
    if (b->fd >= 0)
        close(b->fd);
    b->pixels = NULL;
    b->fd = -1;
    b->size = 0;
}

/** Clip `r` to the desktop. Returns 0 when nothing of it is left. */
static int clip(const struct mem_capture *m, struct rdp_rect *r)
{
    int64_t x1 = r->x, y1 = r->y;
    int64_t x2 = x1 + r->w, y2 = y1 + r->h;

    if (x1 < 0)
        x1 = 0;
    if (y1 < 0)
        y1 = 0;
    if (x2 > (int64_t)m->width)
        x2 = m->width;
    if (y2 > (int64_t)m->height)
        y2 = m->height;
    if (x1 >= x2 || y1 >= y2)
        return 0;
    r->x = (int32_t)x1;
    r->y = (int32_t)y1;
    r->w = (int32_t)(x2 - x1);
    r->h = (int32_t)(y2 - y1);
    return 1;
}

/** The smallest rectangle that holds both. */
static struct rdp_rect bound(const struct rdp_rect *a, const struct rdp_rect *b)
{
    struct rdp_rect r;
    int32_t x2 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int32_t y2 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;

    r.x = a->x < b->x ? a->x : b->x;
    r.y = a->y < b->y ? a->y : b->y;
    r.w = x2 - r.x;
    r.h = y2 - r.y;
    return r;
}

/** Whether `outer` holds all of `inner`. */
static int holds(const struct rdp_rect *outer, const struct rdp_rect *inner)
{
    return inner->x >= outer->x && inner->y >= outer->y &&
           inner->x + inner->w <= outer->x + outer->w && inner->y + inner->h <= outer->y + outer->h;
}

/**
 * Add a clipped rectangle to `d`. A full list becomes one rectangle that
 * holds them all, which costs pixels but never loses a change.
 */
static void damage_add(struct mem_damage *d, const struct rdp_rect *r)
{
    int i;

    if (d->full)
        return;
    for (i = 0; i < d->n; i++) {
        if (holds(&d->rect[i], r))
            return;
        if (holds(r, &d->rect[i])) {
            d->rect[i] = d->rect[--d->n];
            i--;
        }
    }
    if (d->n == RDP_CAPTURE_MAX_RECTS) {
        struct rdp_rect all = *r;

        for (i = 0; i < d->n; i++)
            all = bound(&all, &d->rect[i]);
        d->rect[0] = all;
        d->n = 1;
        return;
    }
    d->rect[d->n++] = *r;
}

/** Add all of `from` to `to`. */
static void damage_merge(struct mem_damage *to, const struct mem_damage *from)
{
    int i;

    if (from->full) {
        to->full = 1;
        to->n = 0;
        return;
    }
    for (i = 0; i < from->n; i++)
        damage_add(to, &from->rect[i]);
}

/** Whether nothing has changed. */
static int damage_empty(const struct mem_damage *d)
{
    return !d->full && d->n == 0;
}

/** Make the poller's descriptor readable. */
static void wake(struct mem_capture *m)
{
    uint64_t one = 1;

    if (write(m->evfd, &one, sizeof(one)) < 0 && errno != EAGAIN)
        perror("rdp: memory: wake");
}

/** Whether a frame waits: requested, with something changed. */
static int frame_ready(const struct mem_capture *m)
{
    return m->requested && !m->lent && !damage_empty(&m->damage);
}

/** The test pattern's background of a row: a ramp of green from the top. */
static uint32_t pattern_shade(const struct mem_capture *m, uint32_t y)
{
    uint32_t shade = (y * 255 / (m->height ? m->height : 1)) & 0xff;

    return 0xff000000u | (shade << 8) | 0x40;
}

/** Draw the test pattern's background over the whole canvas. */
static void pattern_fill(struct mem_capture *m)
{
    uint32_t x, y;

    for (y = 0; y < m->height; y++) {
        uint32_t *row = (uint32_t *)(m->canvas.pixels + (size_t)y * m->stride);
        uint32_t px = pattern_shade(m, y);

        for (x = 0; x < m->width; x++)
            row[x] = px;
    }
}

/** Draw the test pattern's next frame: a band that moves to the right. */
static void pattern_step(struct mem_capture *m)
{
    uint32_t span = m->width > MEM_BAND ? m->width - MEM_BAND : 1;
    uint32_t old = (uint32_t)((m->tick * MEM_STEP) % span);
    uint32_t pos = (uint32_t)(((m->tick + 1) * MEM_STEP) % span);
    struct rdp_rect r;
    uint32_t x, y;

    m->tick++;
    for (y = 0; y < m->height; y++) {
        uint32_t *row = (uint32_t *)(m->canvas.pixels + (size_t)y * m->stride);
        uint32_t px = pattern_shade(m, y);

        for (x = old; x < old + MEM_BAND && x < m->width; x++)
            row[x] = px;
        for (x = pos; x < pos + MEM_BAND && x < m->width; x++)
            row[x] = 0xff000000u | 0xf0f0f0u;
    }
    r.x = (int32_t)old;
    r.y = 0;
    r.w = MEM_BAND;
    r.h = (int32_t)m->height;
    rdp_memory_damage(&m->base, &r);
    r.x = (int32_t)pos;
    rdp_memory_damage(&m->base, &r);
}

/** Parse "WxH" or "WxH@FPS". Returns 0 or -EINVAL. */
static int parse_arg(const char *arg, uint32_t *w, uint32_t *h, uint32_t *fps)
{
    unsigned long a, b, c = 0;
    char *end;

    if (!arg)
        return -EINVAL;
    a = strtoul(arg, &end, 10);
    if (*end != 'x')
        return -EINVAL;
    b = strtoul(end + 1, &end, 10);
    if (*end == '@')
        c = strtoul(end + 1, &end, 10);
    if (*end != '\0' || a == 0 || b == 0 || a > MEM_MAX_SIDE || b > MEM_MAX_SIDE || c > 1000)
        return -EINVAL;
    *w = (uint32_t)a;
    *h = (uint32_t)b;
    *fps = (uint32_t)c;
    return 0;
}

/**
 * Give the desktop its size: new zeroed buffers, and the whole frame
 * damaged. Returns 0 or -errno, with the old buffers kept on failure.
 */
static int set_size(struct mem_capture *m, uint32_t w, uint32_t h)
{
    struct mem_buffer canvas = {-1, NULL, 0}, front = {-1, NULL, 0};
    size_t size = (size_t)w * 4 * h;
    int err;

    err = buffer_alloc(&canvas, size);
    if (err == 0)
        err = buffer_alloc(&front, size);
    if (err) {
        buffer_free(&canvas);
        return err;
    }
    buffer_free(&m->canvas);
    buffer_free(&m->front);
    m->canvas = canvas;
    m->front = front;
    m->width = w;
    m->height = h;
    m->stride = w * 4;
    m->damage.full = 1;
    m->damage.n = 0;
    return 0;
}

static void mem_close(struct rdp_capture *cap);

/** Open a memory desktop of the size, and the pattern's rate, `arg` gives. */
static int mem_open(const char *arg, struct rdp_capture **out)
{
    struct mem_capture *m;
    struct epoll_event ev;
    uint32_t w, h, fps;
    int err;

    err = parse_arg(arg, &w, &h, &fps);
    if (err)
        return err;
    m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->base.ops = &rdp_capture_memory;
    m->canvas.fd = m->front.fd = m->timerfd = m->evfd = m->epfd = -1;
    err = set_size(m, w, h);
    if (err)
        goto fail;
    m->resized = 0;
    m->epfd = epoll_create1(EPOLL_CLOEXEC);
    m->evfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m->epfd < 0 || m->evfd < 0)
        goto fail_errno;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = m->evfd;
    if (epoll_ctl(m->epfd, EPOLL_CTL_ADD, m->evfd, &ev) < 0)
        goto fail_errno;
    if (fps) {
        struct itimerspec its;

        m->timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (m->timerfd < 0)
            goto fail_errno;
        memset(&its, 0, sizeof(its));
        its.it_interval.tv_nsec = 1000000000L / fps;
        if (fps == 1) {
            its.it_interval.tv_sec = 1;
            its.it_interval.tv_nsec = 0;
        }
        its.it_value = its.it_interval;
        if (timerfd_settime(m->timerfd, 0, &its, NULL) < 0)
            goto fail_errno;
        ev.data.fd = m->timerfd;
        if (epoll_ctl(m->epfd, EPOLL_CTL_ADD, m->timerfd, &ev) < 0)
            goto fail_errno;
        pattern_fill(m);
    }
    m->cursor.x = (int32_t)w / 2;
    m->cursor.y = (int32_t)h / 2;
    m->cursor.visible = 1;
    *out = &m->base;
    return 0;

fail_errno:
    err = -errno;
fail:
    mem_close(&m->base);
    return err;
}

/** The epoll descriptor that holds the wake and the clock. */
static int mem_get_fd(struct rdp_capture *cap)
{
    return ((struct mem_capture *)cap)->epfd;
}

/** Drain the wake, draw the test pattern when its clock ran, and report. */
static int mem_dispatch(struct rdp_capture *cap)
{
    struct mem_capture *m = (struct mem_capture *)cap;
    uint64_t count;
    int bits = 0;

    if (read(m->evfd, &count, sizeof(count)) < 0 && errno != EAGAIN)
        return -errno;
    if (m->timerfd >= 0 && read(m->timerfd, &count, sizeof(count)) == sizeof(count))
        pattern_step(m);
    if (frame_ready(m))
        bits |= RDP_CAPTURE_FRAME;
    if (m->cursor_changed)
        bits |= RDP_CAPTURE_CURSOR;
    return bits;
}

/** Note the request, and wake the poller when a frame can go at once. */
static int mem_request(struct rdp_capture *cap, int full)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    m->requested = 1;
    if (full) {
        m->damage.full = 1;
        m->damage.n = 0;
    }
    if (frame_ready(m))
        wake(m);
    return 0;
}

/** Copy the changed rectangles of the canvas to the front buffer. */
static void copy_front(struct mem_capture *m, const struct mem_damage *d)
{
    int i;

    if (d->full) {
        memcpy(m->front.pixels, m->canvas.pixels, m->front.size);
        return;
    }
    for (i = 0; i < d->n; i++) {
        const struct rdp_rect *r = &d->rect[i];
        size_t off = (size_t)r->y * m->stride + (size_t)r->x * 4;
        int32_t y;

        for (y = 0; y < r->h; y++, off += m->stride)
            memcpy(m->front.pixels + off, m->canvas.pixels + off, (size_t)r->w * 4);
    }
}

/** Bring the front buffer up to the canvas and lend it. */
static int mem_acquire(struct rdp_capture *cap, struct rdp_frame *f)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    if (!frame_ready(m))
        return -EAGAIN;
    copy_front(m, &m->damage);
    memset(f, 0, sizeof(*f));
    f->seq = ++m->seq;
    f->time_ns = now_ns();
    f->width = m->width;
    f->height = m->height;
    f->format = RDP_FORMAT_XRGB8888;
    f->kind = RDP_FRAME_MEMORY;
    f->data = m->front.pixels;
    f->stride = m->stride;
    f->memfd = m->front.fd;
    f->mem_offset = 0;
    f->fence_fd = -1;
    if (m->damage.full) {
        f->flags |= RDP_FRAME_FULL;
    } else {
        f->ndamage = m->damage.n;
        memcpy(f->damage, m->damage.rect, sizeof(f->damage[0]) * (size_t)m->damage.n);
    }
    if (m->resized)
        f->flags |= RDP_FRAME_RESIZE | RDP_FRAME_FULL;
    m->resized = 0;
    m->lent_damage = m->damage;
    m->damage.full = 0;
    m->damage.n = 0;
    m->requested = 0;
    m->lent = 1;
    return 0;
}

/** Take the front buffer back, keeping an unsent frame's damage. */
static void mem_release(struct rdp_capture *cap, struct rdp_frame *f, int sent)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    if (!m->lent)
        return;
    m->lent = 0;
    if (!sent) {
        /* The front buffer already shows these changes; the client does not. */
        damage_merge(&m->damage, &m->lent_damage);
        if (f->flags & RDP_FRAME_RESIZE)
            m->resized = 1;
    }
    if (frame_ready(m))
        wake(m);
}

/** Copy out the pointer and clear its change. */
static int mem_cursor(struct rdp_capture *cap, struct rdp_cursor *c)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    *c = m->cursor;
    m->cursor_changed = 0;
    return 0;
}

/** Give the desktop a new size, cleared, unless a frame is lent. */
static int mem_resize(struct rdp_capture *cap, uint32_t w, uint32_t h)
{
    struct mem_capture *m = (struct mem_capture *)cap;
    int err;

    if (w == 0 || h == 0 || w > MEM_MAX_SIDE || h > MEM_MAX_SIDE)
        return -EINVAL;
    if (m->lent)
        return -EBUSY;
    if (w == m->width && h == m->height)
        return 0;
    err = set_size(m, w, h);
    if (err)
        return err;
    m->resized = 1;
    if (m->timerfd >= 0)
        pattern_fill(m);
    if (m->cursor.x >= (int32_t)w)
        m->cursor.x = (int32_t)w - 1;
    if (m->cursor.y >= (int32_t)h)
        m->cursor.y = (int32_t)h - 1;
    if (frame_ready(m))
        wake(m);
    return 0;
}

/** Free the buffers and descriptors; `cap` may be half made by open. */
static void mem_close(struct rdp_capture *cap)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    if (!m)
        return;
    buffer_free(&m->canvas);
    buffer_free(&m->front);
    if (m->timerfd >= 0)
        close(m->timerfd);
    if (m->evfd >= 0)
        close(m->evfd);
    if (m->epfd >= 0)
        close(m->epfd);
    free(m);
}

const struct rdp_capture_ops rdp_capture_memory = {
    .name = "memory",
    .open = mem_open,
    .get_fd = mem_get_fd,
    .dispatch = mem_dispatch,
    .request = mem_request,
    .acquire = mem_acquire,
    .release = mem_release,
    .cursor = mem_cursor,
    .resize = mem_resize,
    .close = mem_close,
};

/** The canvas, as capture.h says. */
uint8_t *rdp_memory_pixels(struct rdp_capture *cap, uint32_t *width, uint32_t *height,
                           uint32_t *stride)
{
    struct mem_capture *m = (struct mem_capture *)cap;

    *width = m->width;
    *height = m->height;
    *stride = m->stride;
    return m->canvas.pixels;
}

/** Clip and record a change, as capture.h says. */
void rdp_memory_damage(struct rdp_capture *cap, const struct rdp_rect *rect)
{
    struct mem_capture *m = (struct mem_capture *)cap;
    struct rdp_rect r = *rect;
    int was_ready = frame_ready(m);

    if (r.w <= 0 || r.h <= 0 || !clip(m, &r))
        return;
    damage_add(&m->damage, &r);
    if (!was_ready && frame_ready(m))
        wake(m);
}

/** Move or change the pointer, as capture.h says. */
void rdp_memory_cursor(struct rdp_capture *cap, int32_t x, int32_t y, int visible,
                       const uint32_t *argb, uint32_t width, uint32_t height, uint32_t hot_x,
                       uint32_t hot_y)
{
    struct mem_capture *m = (struct mem_capture *)cap;
    struct rdp_cursor *c = &m->cursor;

    if (argb && width <= MEM_CURSOR_MAX && height <= MEM_CURSOR_MAX) {
        memcpy(m->cursor_argb, argb, (size_t)width * height * 4);
        c->argb = m->cursor_argb;
        c->width = width;
        c->height = height;
        c->hot_x = hot_x < width ? hot_x : 0;
        c->hot_y = hot_y < height ? hot_y : 0;
        c->serial++;
    }
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x >= (int32_t)m->width)
        x = (int32_t)m->width - 1;
    if (y >= (int32_t)m->height)
        y = (int32_t)m->height - 1;
    if (argb || c->x != x || c->y != y || c->visible != visible) {
        c->x = x;
        c->y = y;
        c->visible = visible;
        if (!m->cursor_changed)
            wake(m);
        m->cursor_changed = 1;
    }
}
