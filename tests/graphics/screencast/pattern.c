/*
 * pattern.c: a Wayland client that draws the moving pattern of pattern.h,
 * one step further in each frame the compositor asks for.
 *
 *   pattern [-f] [-m] [-s WxH] [-n FRAMES]
 *
 * It maps an xdg-shell toplevel titled `rach2-pattern`, of the size the
 * compositor configures, or WxH (640x480) when the compositor leaves the
 * choice to it, or full screen on the compositor's choice of output with -f,
 * and draws into shared-memory buffers of XRGB8888. Each frame callback
 * advances the step by one and draws it, so the step on the screen counts
 * the frames the compositor has shown of the window. With -m it draws
 * pattern.h's position marks and the step's bar over the pattern, for a
 * reader of a lossy recording; a surface too small to hold them draws the
 * pattern alone and says so. It prints
 *
 *   pattern: drawing WxH window|fullscreen[ marks]
 *   pattern: result: steps N
 *
 * the first line once the first frame of each size is committed, so a
 * window that the compositor resizes prints it again; the second when it
 * ends: after FRAMES frames with -n, when the compositor closes its window,
 * or on SIGINT or SIGTERM. The status is 0 unless the client could not run.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>

#include "pattern.h"
#include "xdg-shell-client-protocol.h"

enum { NBUFFERS = 3 };

struct buffer {
    struct wl_buffer *wl;
    uint32_t *pixels;
    size_t size;
    int busy; /* the compositor holds it until its release */
};

static struct {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct buffer buffers[NBUFFERS];
    int width, height;  /* of the buffers */
    int want_w, want_h; /* the last configure's size, 0 for ours */
    int def_w, def_h;   /* the size when the compositor leaves it */
    int configured;
    int frame_due;                /* a frame callback came and nothing drew */
    int announced_w, announced_h; /* the size the last line printed */
    int fullscreen;
    int marks;            /* -m: draw the position marks and the bar */
    unsigned long frames; /* frames to draw, 0 for no limit */
    unsigned long steps;  /* frames drawn */
    int closed;
} app;

static volatile sig_atomic_t stop;

/** Print a diagnostic and exit with status 1. */
static void die(const char *what)
{
    fprintf(stderr, "pattern: %s\n", what);
    exit(1);
}

/** Ask the main loop to end, on SIGINT or SIGTERM. */
static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

/** Mark a buffer free once the compositor has released it. */
static void buffer_release(void *data, struct wl_buffer *wl)
{
    (void)wl;
    ((struct buffer *)data)->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = {buffer_release};

/** Destroy the buffers and unmap their pool. */
static void free_buffers(void)
{
    int i;

    for (i = 0; i < NBUFFERS; i++) {
        struct buffer *b = &app.buffers[i];
        if (b->wl)
            wl_buffer_destroy(b->wl);
        if (b->pixels)
            munmap(b->pixels, b->size);
        memset(b, 0, sizeof(*b));
    }
}

/** Make NBUFFERS buffers of @w by @h in one shared-memory pool. */
static void make_buffers(int w, int h)
{
    size_t one = (size_t)w * h * 4;
    struct wl_shm_pool *pool;
    uint8_t *map;
    int fd, i;

    free_buffers();
    fd = memfd_create("rach2-pattern", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)(one * NBUFFERS)) < 0)
        die("cannot make the shared memory");
    map = mmap(NULL, one * NBUFFERS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED)
        die("cannot map the shared memory");
    pool = wl_shm_create_pool(app.shm, fd, (int32_t)(one * NBUFFERS));
    for (i = 0; i < NBUFFERS; i++) {
        struct buffer *b = &app.buffers[i];
        b->wl = wl_shm_pool_create_buffer(pool, (int32_t)(one * i), w, h, w * 4,
                                          WL_SHM_FORMAT_XRGB8888);
        wl_buffer_add_listener(b->wl, &buffer_listener, b);
        b->pixels = (uint32_t *)(map + one * i);
        /* Each buffer unmaps its own part; the first unmaps all at the end. */
        b->size = i == 0 ? one * NBUFFERS : 0;
    }
    wl_shm_pool_destroy(pool);
    close(fd);
    app.width = w;
    app.height = h;
}

/** Fill @b with the pattern of @step. */
static void fill(struct buffer *b, uint16_t step)
{
    uint32_t c[2];
    int x, y;

    c[0] = 0xff000000u | pattern_colour(step, 0);
    c[1] = 0xff000000u | pattern_colour(step, 1);
    for (y = 0; y < app.height; y++) {
        uint32_t *row = b->pixels + (size_t)y * app.width;
        int kind = (y / PATTERN_CELL) & 1;
        for (x = 0; x < app.width; x++)
            row[x] = c[kind ^ ((x / PATTERN_CELL) & 1)];
    }
}

/** Fill the rectangle of @w by @h at @x, @y of @b with @colour, 0xRRGGBB. */
static void rect(struct buffer *b, int x, int y, int w, int h, uint32_t colour)
{
    int i, j;

    for (j = y; j < y + h; j++)
        for (i = x; i < x + w; i++)
            b->pixels[(size_t)j * app.width + i] = 0xff000000u | colour;
}

/** Give whether the surface holds pattern.h's marks and bar. */
static int marks_fit(void)
{
    return app.width >= PATTERN_MARK_MIN_W && app.height >= PATTERN_MARK_MIN_H;
}

/** Draw pattern.h's position marks and the bar of @step over @b. */
static void fill_marks(struct buffer *b, uint16_t step)
{
    unsigned x, y, code;
    int i, k, cx, cy, bar = (int)pattern_bar_left((unsigned)app.width);

    for (i = 0; i < PATTERN_MARKS; i++) {
        pattern_mark_origin(i, (unsigned)app.width, (unsigned)app.height, &x, &y);
        code = pattern_mark_code(i);
        rect(b, (int)x - PATTERN_MARK_BORDER, (int)y - PATTERN_MARK_BORDER,
             PATTERN_MARK_SIZE + 2 * PATTERN_MARK_BORDER,
             PATTERN_MARK_SIZE + 2 * PATTERN_MARK_BORDER, PATTERN_MARK_GREY);
        for (k = 0; k < PATTERN_MARK_GRID * PATTERN_MARK_GRID; k++) {
            cx = (int)x + k % PATTERN_MARK_GRID * PATTERN_MARK_CELL;
            cy = (int)y + k / PATTERN_MARK_GRID * PATTERN_MARK_CELL;
            rect(b, cx, cy, PATTERN_MARK_CELL, PATTERN_MARK_CELL,
                 code >> k & 1 ? PATTERN_MARK_WHITE : PATTERN_MARK_BLACK);
        }
    }
    rect(b, bar - PATTERN_MARK_BORDER, PATTERN_MARK_INSET - PATTERN_MARK_BORDER,
         PATTERN_BAR_WIDTH + 2 * PATTERN_MARK_BORDER,
         2 * PATTERN_BAR_CELL + 2 * PATTERN_MARK_BORDER, PATTERN_MARK_GREY);
    for (k = 0; k < PATTERN_BAR_BITS; k++) {
        int one = step >> k & 1;
        cx = bar + k * PATTERN_BAR_CELL;
        rect(b, cx, PATTERN_MARK_INSET, PATTERN_BAR_CELL, PATTERN_BAR_CELL,
             one ? PATTERN_MARK_WHITE : PATTERN_MARK_BLACK);
        rect(b, cx, PATTERN_MARK_INSET + PATTERN_BAR_CELL, PATTERN_BAR_CELL, PATTERN_BAR_CELL,
             one ? PATTERN_MARK_BLACK : PATTERN_MARK_WHITE);
    }
}

static void draw(void);

/** Draw the next step: the compositor is ready for a new frame. */
static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)data;
    (void)time;
    wl_callback_destroy(cb);
    app.frame_due = 1;
    draw();
}

static const struct wl_callback_listener frame_listener = {frame_done};

/** Draw the next step when a frame is due and a buffer is free. */
static void draw(void)
{
    struct wl_callback *cb;
    struct buffer *b = NULL;
    int i;

    if (!app.configured || !app.frame_due || app.closed)
        return;
    if (app.frames && app.steps >= app.frames)
        return;
    for (i = 0; i < NBUFFERS && !b; i++)
        if (!app.buffers[i].busy)
            b = &app.buffers[i];
    if (!b)
        return;
    fill(b, (uint16_t)app.steps);
    if (app.marks && marks_fit())
        fill_marks(b, (uint16_t)app.steps);
    app.steps++;
    b->busy = 1;
    app.frame_due = 0;
    wl_surface_attach(app.surface, b->wl, 0, 0);
    wl_surface_damage_buffer(app.surface, 0, 0, app.width, app.height);
    cb = wl_surface_frame(app.surface);
    wl_callback_add_listener(cb, &frame_listener, NULL);
    wl_surface_commit(app.surface);
    if (app.width != app.announced_w || app.height != app.announced_h) {
        printf("pattern: drawing %dx%d %s%s\n", app.width, app.height,
               app.fullscreen ? "fullscreen" : "window", app.marks && marks_fit() ? " marks" : "");
        if (app.marks && !marks_fit())
            fprintf(stderr, "pattern: marks need %dx%d or more\n", PATTERN_MARK_MIN_W,
                    PATTERN_MARK_MIN_H);
        fflush(stdout);
        app.announced_w = app.width;
        app.announced_h = app.height;
    }
}

/** Answer the compositor's ping, so that the window is not taken as hung. */
static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {wm_ping};

/** Acknowledge a configure, make buffers of its size and draw. */
static void surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    int w = app.want_w ? app.want_w : app.def_w;
    int h = app.want_h ? app.want_h : app.def_h;

    (void)data;
    xdg_surface_ack_configure(s, serial);
    /* The compositor keeps its own mapping of a pool it still reads. */
    if (w != app.width || h != app.height)
        make_buffers(w, h);
    if (!app.configured) {
        app.configured = 1;
        app.frame_due = 1;
    }
    draw();
}

static const struct xdg_surface_listener surface_listener = {surface_configure};

/** Keep the size the compositor asks for; 0 leaves it to the client. */
static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
                               struct wl_array *states)
{
    (void)data;
    (void)t;
    (void)states;
    app.want_w = w;
    app.want_h = h;
}

/** End the client when the compositor closes its window. */
static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)data;
    (void)t;
    app.closed = 1;
}

/** Ignore the bounds the compositor suggests. */
static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h)
{
    (void)data;
    (void)t;
    (void)w;
    (void)h;
}

/** Ignore the window manager's capabilities. */
static void toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps)
{
    (void)data;
    (void)t;
    (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {toplevel_configure, toplevel_close,
                                                               toplevel_bounds, toplevel_caps};

/** Bind the compositor, shared memory and xdg-shell globals. */
static void global(void *data, struct wl_registry *r, uint32_t name, const char *iface,
                   uint32_t version)
{
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        app.compositor =
            wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        app.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        app.wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
}

/** Ignore a global's removal: the client binds none that goes away. */
static void global_remove(void *data, struct wl_registry *r, uint32_t name)
{
    (void)data;
    (void)r;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

/** Print the usage and exit with status 2. */
static void usage(void)
{
    fprintf(stderr, "usage: pattern [-f] [-m] [-s WxH] [-n FRAMES]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    struct wl_registry *registry;
    struct pollfd pfd;
    int opt;

    app.def_w = 640;
    app.def_h = 480;
    while ((opt = getopt(argc, argv, "fms:n:")) != -1) {
        switch (opt) {
        case 'f':
            app.fullscreen = 1;
            break;
        case 'm':
            app.marks = 1;
            break;
        case 's':
            if (sscanf(optarg, "%dx%d", &app.def_w, &app.def_h) != 2 || app.def_w <= 0 ||
                app.def_h <= 0)
                usage();
            break;
        case 'n':
            app.frames = strtoul(optarg, NULL, 10);
            break;
        default:
            usage();
        }
    }
    if (optind != argc)
        usage();

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    app.display = wl_display_connect(NULL);
    if (!app.display)
        die("cannot connect to the Wayland display");
    registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(app.display);
    if (!app.compositor || !app.shm || !app.wm)
        die("the compositor lacks wl_compositor, wl_shm or xdg_wm_base");
    xdg_wm_base_add_listener(app.wm, &wm_listener, NULL);

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm, app.surface);
    xdg_surface_add_listener(app.xdg_surface, &surface_listener, NULL);
    app.toplevel = xdg_surface_get_toplevel(app.xdg_surface);
    xdg_toplevel_add_listener(app.toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(app.toplevel, "rach2-pattern");
    xdg_toplevel_set_app_id(app.toplevel, "rach2-pattern");
    if (app.fullscreen)
        xdg_toplevel_set_fullscreen(app.toplevel, NULL);
    wl_surface_commit(app.surface);

    pfd.fd = wl_display_get_fd(app.display);
    pfd.events = POLLIN;
    while (!stop && !app.closed && !(app.frames && app.steps >= app.frames)) {
        while (wl_display_prepare_read(app.display) != 0)
            wl_display_dispatch_pending(app.display);
        if (wl_display_flush(app.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(app.display);
            die("the Wayland connection failed");
        }
        if (poll(&pfd, 1, -1) < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR)
                continue;
            die("poll failed");
        }
        if (wl_display_read_events(app.display) < 0)
            die("the Wayland connection failed");
        wl_display_dispatch_pending(app.display);
    }
    printf("pattern: result: steps %lu\n", app.steps);
    fflush(stdout);
    free_buffers();
    wl_display_disconnect(app.display);
    return 0;
}
