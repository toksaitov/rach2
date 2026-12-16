/* Copy a Wayland output directly into a shared-memory picture on request. */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <wayland-client.h>

#include "capture.h"
#include "damage.h"
#include "wlr-screencopy-client.h"

extern const struct rdp_capture_ops rdp_capture_wayland;

/* A copy that fails is tried again at once, since a mode change cancels the
 * copy under way; after this many failures in a row the output counts as off,
 * and the tries are RETRY_MS apart, twice as long after each, up to
 * RETRY_MS << RETRY_DOUBLINGS. */
#define FAILURES_OFF    3
#define RETRY_MS        125
#define RETRY_DOUBLINGS 5

struct wayland_capture {
    struct rdp_capture base;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_callback *sync;
    struct wl_shm *shm;
    struct wl_output *output;
    struct zwlr_screencopy_manager_v1 *manager;
    struct zwlr_screencopy_frame_v1 *copy;
    struct wl_buffer *buffer;
    struct rdp_frame frame;
    struct rdp_damage damage;
    int epfd;
    int timer; /* of the next try while the output is off */
    int fd;
    uint8_t *pixels;
    size_t size;
    uint8_t *reference; /* of size bytes: the picture last given back unsent */
    uint32_t want_output;
    uint32_t output_id;
    uint32_t shm_format; /* of the buffer, as the compositor named it */
    uint32_t last_width, last_height, last_format;
    uint64_t serial;
    int overlay;
    int failed; /* the errno that ended the source */
    int off;    /* dispatch() has yet to report RDP_CAPTURE_OFF */
    int resting; /* the timer runs, and no copy starts before it ends */
    int requested;
    int ready;
    int lent;
    int flip;
    int waiting_damage;
    int compare; /* the copy under way is whole; compare it with reference */
    unsigned failures; /* copies that failed since the last good one */
};

/** Watch the display's write readiness only while its socket is full. */
static void flush(struct wayland_capture *w)
{
    struct epoll_event ev = {.events = EPOLLIN};
    int fd = wl_display_get_fd(w->display);

    if (wl_display_flush(w->display) < 0) {
        if (errno != EAGAIN) {
            w->failed = errno;
            return;
        }
        ev.events |= EPOLLOUT;
    }
    if (epoll_ctl(w->epfd, EPOLL_CTL_MOD, fd, &ev) < 0)
        w->failed = errno;
}

/** Drop the client buffer and mapping after its request has finished. */
static void free_buffer(struct wayland_capture *w)
{
    if (w->buffer)
        wl_buffer_destroy(w->buffer);
    if (w->pixels)
        munmap(w->pixels, w->size);
    if (w->fd >= 0)
        close(w->fd);
    free(w->reference);
    w->buffer = NULL;
    w->pixels = NULL;
    w->reference = NULL;
    w->fd = -1;
}

/** Name a wl_shm format as the frame's, or 0. A desktop's alpha is ignored. */
static uint32_t frame_format(uint32_t shm_format)
{
    switch (shm_format) {
    case WL_SHM_FORMAT_XRGB8888:
        return RDP_FORMAT_XRGB8888;
    case WL_SHM_FORMAT_ARGB8888:
        return RDP_FORMAT_ARGB8888;
    case WL_SHM_FORMAT_XBGR8888: /* what wlroots reads back from a GLES buffer */
    case WL_SHM_FORMAT_ABGR8888:
        return RDP_FORMAT_XBGR8888;
    }
    return 0;
}

/**
 * Allocate a writable buffer with the layout the compositor requested.
 * Returns 0 when the buffer of the last copy has that layout and is kept,
 * 1 when a new one was made, or -errno.
 */
static int make_buffer(struct wayland_capture *w, uint32_t shm_format, uint32_t width,
                       uint32_t height, uint32_t stride)
{
    uint32_t format = frame_format(shm_format);
    struct wl_shm_pool *pool;
    size_t size = (size_t)stride * height;

    if (!format)
        return -ENOTSUP;
    if (!width || !height || width > 8192 || height > 8192 || stride < width * 4 ||
        (uint64_t)stride * height > INT32_MAX)
        return -EPROTO;
    if (w->buffer && w->frame.width == width && w->frame.height == height &&
        w->frame.stride == stride && w->shm_format == shm_format)
        return 0;
    free_buffer(w);
    w->fd = memfd_create("rdp-wayland", MFD_CLOEXEC);
    if (w->fd < 0 || ftruncate(w->fd, (off_t)size) < 0)
        return -errno;
    w->pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd, 0);
    if (w->pixels == MAP_FAILED) {
        w->pixels = NULL;
        return -errno;
    }
    w->size = size;
    pool = wl_shm_create_pool(w->shm, w->fd, (int32_t)size);
    if (!pool)
        return -ENOMEM;
    w->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, shm_format);
    wl_shm_pool_destroy(pool);
    if (!w->buffer)
        return -ENOMEM;
    w->shm_format = shm_format;
    w->frame = (struct rdp_frame){
        .kind = RDP_FRAME_MEMORY,
        .data = w->pixels,
        .memfd = w->fd,
        .fence_fd = -1,
        .width = width,
        .height = height,
        .format = format,
        .stride = stride,
    };
    return 1;
}

/**
 * Drop a copy that failed, whose next picture must be whole, and try again:
 * at once, or after a while when the output seems to be off. No failure of a
 * copy ends the source, since an output that is off comes back, another may
 * take its place, and memory that is short may be had later.
 */
static void copy_failed(struct wayland_capture *w)
{
    struct itimerspec rest = {0};
    unsigned shift;

    if (w->copy)
        zwlr_screencopy_frame_v1_destroy(w->copy);
    w->copy = NULL;
    w->waiting_damage = 0;
    w->compare = 0;
    rdp_damage_full(&w->damage);
    if (++w->failures < FAILURES_OFF)
        return;
    shift = w->failures - FAILURES_OFF;
    if (shift > RETRY_DOUBLINGS)
        shift = RETRY_DOUBLINGS;
    rest.it_value.tv_sec = (RETRY_MS << shift) / 1000;
    rest.it_value.tv_nsec = (RETRY_MS << shift) % 1000 * 1000000L;
    timerfd_settime(w->timer, 0, &rest, NULL);
    w->resting = 1;
    w->off = 1;
}

/** Keep a copy of the picture in the buffer, to compare the next with. */
static int keep_reference(struct wayland_capture *w)
{
    if (!w->reference && !(w->reference = malloc(w->size)))
        return -ENOMEM;
    memcpy(w->reference, w->pixels, w->size);
    return 0;
}

/**
 * Give the compositor a buffer, asking it to wait for damage when nothing
 * is owed. A picture given back unsent left damage that must reach the
 * client though nothing changes again, so the copy after it is taken at
 * once, and what changed since that picture, still in the buffer, is found
 * by comparing the two: a copy that does not wait reports no damage.
 */
static void on_buffer(void *data, struct zwlr_screencopy_frame_v1 *copy, uint32_t shm_format,
                      uint32_t width, uint32_t height, uint32_t stride)
{
    struct wayland_capture *w = data;
    int rc = make_buffer(w, shm_format, width, height, stride);

    if (rc < 0) {
        copy_failed(w);
        return;
    }
    if (w->last_width != width || w->last_height != height || w->last_format != w->frame.format)
        rdp_damage_full(&w->damage);
    if (!w->damage.full && w->damage.n && (rc > 0 || keep_reference(w) < 0))
        rdp_damage_full(&w->damage);
    w->compare = !w->damage.full && w->damage.n;
    w->waiting_damage = !w->damage.full && !w->damage.n;
    if (w->waiting_damage)
        zwlr_screencopy_frame_v1_copy_with_damage(copy, w->buffer);
    else
        zwlr_screencopy_frame_v1_copy(copy, w->buffer);
}

/** Record the buffer's orientation. */
static void on_flags(void *data, struct zwlr_screencopy_frame_v1 *copy, uint32_t flags)
{
    struct wayland_capture *w = data;

    (void)copy;
    w->flip = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

/** Add the compositor's damage, in output coordinates. */
static void on_damage(void *data, struct zwlr_screencopy_frame_v1 *copy, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height)
{
    struct wayland_capture *w = data;
    struct rdp_rect r = {(int32_t)x, (int32_t)y, (int32_t)width, (int32_t)height};

    (void)copy;
    rdp_damage_add(&w->damage, r, w->frame.width, w->frame.height);
}

/** Turn a bottom-up buffer into a top-down picture after the copy. */
static int flip_picture(struct wayland_capture *w)
{
    uint32_t y;
    size_t stride = w->frame.stride;
    uint8_t *row = malloc(stride);

    if (!row)
        return -ENOMEM;
    for (y = 0; y < w->frame.height / 2; y++) {
        uint8_t *top = w->pixels + y * stride;
        uint8_t *bottom = w->pixels + (w->frame.height - 1 - y) * stride;

        memcpy(row, top, stride);
        memcpy(top, bottom, stride);
        memcpy(bottom, row, stride);
    }
    free(row);
    rdp_damage_full(&w->damage);
    return 0;
}

/** Publish the completed picture. The compositor is done writing it. */
static void on_ready(void *data, struct zwlr_screencopy_frame_v1 *copy, uint32_t sec_hi,
                     uint32_t sec_lo, uint32_t nsec)
{
    struct wayland_capture *w = data;
    uint64_t sec = (uint64_t)sec_hi << 32 | sec_lo;

    if (w->flip && flip_picture(w) < 0) {
        copy_failed(w);
        return;
    }
    zwlr_screencopy_frame_v1_destroy(copy);
    w->copy = NULL;
    w->waiting_damage = 0;
    if (w->compare)
        rdp_damage_compare(&w->damage, &w->frame, w->reference, w->frame.stride);
    w->compare = 0;
    w->frame.time_ns = sec * 1000000000u + nsec;
    w->failures = 0;
    w->ready = 1;
}

/** The compositor took no picture: the mode changed, or the output is off. */
static void on_failed(void *data, struct zwlr_screencopy_frame_v1 *copy)
{
    (void)copy;
    copy_failed(data);
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = on_buffer,
    .flags = on_flags,
    .damage = on_damage,
    .ready = on_ready,
    .failed = on_failed,
};

/** Start the next copy only when a request, an output and the buffer are free. */
static void start_copy(struct wayland_capture *w)
{
    while (!w->failed && !w->sync && w->requested && !w->copy && !w->ready && !w->lent &&
           !w->resting) {
        if (w->output)
            w->copy = zwlr_screencopy_manager_v1_capture_output(w->manager, w->overlay, w->output);
        if (w->copy)
            zwlr_screencopy_frame_v1_add_listener(w->copy, &frame_listener, w);
        else
            copy_failed(w);
    }
}

/** Locate the screen copy manager, shared memory and the selected output. */
static void on_global(void *data, struct wl_registry *registry, uint32_t name, const char *iface,
                      uint32_t version)
{
    struct wayland_capture *w = data;

    if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 && version >= 2 && !w->manager)
        w->manager = wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 2);
    else if (strcmp(iface, wl_shm_interface.name) == 0 && !w->shm)
        w->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_output_interface.name) == 0 && !w->output &&
             (!w->want_output || w->want_output == name)) {
        w->output = wl_registry_bind(registry, name, &wl_output_interface, 1);
        w->output_id = name;
    }
}

static void on_global_remove(void *data, struct wl_registry *registry, uint32_t name);

static const struct wl_registry_listener registry_listener = {
    .global = on_global,
    .global_remove = on_global_remove,
};

/** Complete global discovery and issue a request that arrived in the meantime. */
static void on_sync(void *data, struct wl_callback *callback, uint32_t serial)
{
    struct wayland_capture *w = data;

    (void)serial;
    wl_callback_destroy(callback);
    w->sync = NULL;
    if (!w->manager || !w->shm || (w->want_output && !w->output))
        w->failed = ENOTSUP;
    start_copy(w);
}

static const struct wl_callback_listener sync_listener = {.done = on_sync};

/** List the display's globals, binding those still wanted. Returns 0 or -ENOMEM. */
static int list_globals(struct wayland_capture *w)
{
    if (w->registry)
        wl_registry_destroy(w->registry);
    if (w->sync)
        wl_callback_destroy(w->sync);
    w->registry = wl_display_get_registry(w->display);
    w->sync = wl_display_sync(w->display);
    if (!w->registry || !w->sync)
        return -ENOMEM;
    wl_registry_add_listener(w->registry, &registry_listener, w);
    wl_callback_add_listener(w->sync, &sync_listener, w);
    return 0;
}

/**
 * The output went: take the default one anew, from those there are or the
 * next to come. An output chosen by its id has no other in its place.
 */
static void on_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    struct wayland_capture *w = data;

    (void)registry;
    if (!w->output || name != w->output_id)
        return;
    if (w->want_output) {
        w->failed = EPIPE;
        return;
    }
    wl_output_destroy(w->output);
    w->output = NULL;
    if (w->copy)
        copy_failed(w);
    if (list_globals(w) < 0)
        w->failed = ENOMEM;
}

/** Close the Wayland connection, buffer and poll descriptor. */
static void capture_close(struct rdp_capture *cap)
{
    struct wayland_capture *w = (struct wayland_capture *)cap;

    if (w->copy)
        zwlr_screencopy_frame_v1_destroy(w->copy);
    free_buffer(w);
    if (w->sync)
        wl_callback_destroy(w->sync);
    if (w->registry)
        wl_registry_destroy(w->registry);
    if (w->output)
        wl_output_destroy(w->output);
    if (w->shm)
        wl_shm_destroy(w->shm);
    if (w->manager)
        zwlr_screencopy_manager_v1_destroy(w->manager);
    if (w->display)
        wl_display_disconnect(w->display);
    if (w->timer >= 0)
        close(w->timer);
    if (w->epfd >= 0)
        close(w->epfd);
    free(w);
}

/** Open the session display; ARG is default or a global id, with optional +cursor. */
static int capture_open(const char *arg, struct rdp_capture **out)
{
    struct wayland_capture *w;
    struct epoll_event ev = {.events = EPOLLIN};
    unsigned long output_id = 0;
    const char *suffix;
    int rc;

    if (!arg)
        return -EINVAL;
    if (strncmp(arg, "default", 7) == 0) {
        suffix = arg + 7;
    } else {
        char *end;

        output_id = strtoul(arg, &end, 10);
        if (end == arg || !output_id || output_id > UINT32_MAX)
            return -EINVAL;
        suffix = end;
    }
    if (*suffix && strcmp(suffix, "+cursor") != 0)
        return -EINVAL;
    w = calloc(1, sizeof(*w));
    if (!w)
        return -ENOMEM;
    w->base.ops = &rdp_capture_wayland;
    w->want_output = (uint32_t)output_id;
    w->overlay = *suffix != '\0';
    w->fd = -1;
    w->epfd = epoll_create1(EPOLL_CLOEXEC);
    w->timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    w->display = wl_display_connect(NULL);
    if (w->epfd < 0 || w->timer < 0 || !w->display ||
        epoll_ctl(w->epfd, EPOLL_CTL_ADD, w->timer, &ev) < 0 ||
        epoll_ctl(w->epfd, EPOLL_CTL_ADD, wl_display_get_fd(w->display), &ev) < 0) {
        rc = -errno;
        goto fail;
    }
    rc = list_globals(w);
    if (rc < 0)
        goto fail;
    flush(w);
    rc = -w->failed;
    if (rc)
        goto fail;
    *out = &w->base;
    return 0;

fail:
    capture_close(&w->base);
    return rc;
}

/** Return the poll descriptor for incoming and deferred requests. */
static int capture_fd(struct rdp_capture *cap)
{
    return ((struct wayland_capture *)cap)->epfd;
}

/** Read whatever the display already sent without waiting for an event. */
static int capture_dispatch(struct rdp_capture *cap)
{
    struct wayland_capture *w = (struct wayland_capture *)cap;
    struct pollfd pfd = {.fd = wl_display_get_fd(w->display), .events = POLLIN};
    uint64_t ticks;
    int bits;

    if (read(w->timer, &ticks, sizeof(ticks)) == sizeof(ticks))
        w->resting = 0;
    while (wl_display_prepare_read(w->display) != 0)
        if (wl_display_dispatch_pending(w->display) < 0)
            return -EPIPE;
    if (poll(&pfd, 1, 0) > 0 && pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
        if (wl_display_read_events(w->display) < 0)
            return -EPIPE;
    } else {
        wl_display_cancel_read(w->display);
    }
    if (wl_display_dispatch_pending(w->display) < 0)
        return -EPIPE;
    start_copy(w);
    flush(w);
    if (w->failed)
        return -w->failed;
    bits = w->ready ? RDP_CAPTURE_FRAME : w->off ? RDP_CAPTURE_OFF : 0;
    w->off = 0;
    return bits;
}

/**
 * Request a copy, discarding an unclaimed picture when a client needs a
 * fresh one, which an output that was off is then tried for at once.
 */
static int capture_request(struct rdp_capture *cap, int full)
{
    struct wayland_capture *w = (struct wayland_capture *)cap;

    if (full && w->copy && w->waiting_damage) {
        zwlr_screencopy_frame_v1_destroy(w->copy);
        w->copy = NULL;
        w->waiting_damage = 0;
        free_buffer(w);
    }
    if (full) {
        w->ready = 0;
        w->resting = 0;
    }
    if (full || !w->serial)
        rdp_damage_full(&w->damage);
    w->requested = 1;
    start_copy(w);
    flush(w);
    return -w->failed;
}

/**
 * Lend the picture and the damage collected up to its completion. What is
 * asked while it is lent, a whole picture, holds for the next.
 */
static int capture_acquire(struct rdp_capture *cap, struct rdp_frame *frame)
{
    struct wayland_capture *w = (struct wayland_capture *)cap;

    if (!w->ready)
        return -EAGAIN;
    *frame = w->frame;
    if (w->serial && (w->last_width != frame->width || w->last_height != frame->height))
        frame->flags |= RDP_FRAME_RESIZE;
    frame->seq = ++w->serial;
    rdp_damage_set_frame(&w->damage, frame);
    memset(&w->damage, 0, sizeof(w->damage));
    w->ready = w->requested = 0;
    w->lent = 1;
    return 0;
}

/** Return the buffer; an unsent picture gives its damage to the next copy. */
static void capture_release(struct rdp_capture *cap, struct rdp_frame *frame, int sent)
{
    struct wayland_capture *w = (struct wayland_capture *)cap;
    int i;

    if (!w->lent)
        return;
    w->lent = 0;
    if (sent) {
        w->last_width = frame->width;
        w->last_height = frame->height;
        w->last_format = frame->format;
    } else {
        if (frame->flags & RDP_FRAME_FULL)
            rdp_damage_full(&w->damage);
        for (i = 0; i < frame->ndamage; i++)
            rdp_damage_add(&w->damage, frame->damage[i], frame->width, frame->height);
    }
    start_copy(w);
    flush(w);
}

const struct rdp_capture_ops rdp_capture_wayland = {
    .name = "wayland",
    .open = capture_open,
    .get_fd = capture_fd,
    .dispatch = capture_dispatch,
    .request = capture_request,
    .acquire = capture_acquire,
    .release = capture_release,
    .close = capture_close,
};
