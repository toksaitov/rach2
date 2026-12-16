/*
 * view.c: the remote desktop of view.h through an RDP client with no window,
 * built on FreeRDP, whose pictures are read as soon as they are decoded.
 */

#include "view.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <freerdp/freerdp.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/constants.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <freerdp/utils/gfx.h>
#include <freerdp/version.h>

/* How long the first picture may take once the connection stands. */
#define FIRST_PICTURE (30 * INT64_C(1000000000))

/** FreeRDP's context of one connection, with the view behind it. */
struct context {
    rdpClientContext common; /* first, as FreeRDP requires */
    struct view *view;
};

struct view {
    rdpContext *rdp;
    pthread_t thread; /* runs the connection once it stands */
    int running;

    /* The rest is shared with FreeRDP's threads, under `lock`. `changed` is
     * signalled at every shot and at the connection's end. */
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int ended;
    int broken; /* shots are missing: no memory, or a new size */
    unsigned long updates;

    uint8_t *luma; /* the whole desktop, width * height */
    int width;
    int height;

    struct area watch[VIEW_AREAS];
    int nwatch;
    struct shot *shots;
    size_t nshots;
    size_t room;

    int ncodecs;
    struct view_codec codec[VIEW_CODECS];

    pcRdpgfxSurfaceCommand gfx_command; /* FreeRDP's own handlers, */
    pSurfaceBits surface_bits;          /* called after the count */
    pBitmapUpdate bitmap_update;
};

int64_t view_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static struct view *view_of(rdpContext *rdp)
{
    return ((struct context *)rdp)->view;
}

/** Count one picture of a codec. FreeRDP's names are constant strings. */
static void count_codec(struct view *v, const char *name)
{
    int i;

    pthread_mutex_lock(&v->lock);
    for (i = 0; i < v->ncodecs; i++) {
        if (strcmp(v->codec[i].name, name) == 0)
            break;
    }
    if (i == v->ncodecs && i < VIEW_CODECS) {
        v->codec[i].name = name;
        v->codec[i].pictures = 0;
        v->ncodecs++;
    }
    if (i < VIEW_CODECS)
        v->codec[i].pictures++;
    pthread_mutex_unlock(&v->lock);
}

static UINT on_gfx_command(RdpgfxClientContext *gfx, const RDPGFX_SURFACE_COMMAND *cmd)
{
    rdpGdi *gdi = gfx->custom;
    struct view *v = view_of(gdi->context);

    count_codec(v, rdpgfx_get_codec_id_string((UINT16)cmd->codecId));
    return v->gfx_command(gfx, cmd);
}

static BOOL on_surface_bits(rdpContext *rdp, const SURFACE_BITS_COMMAND *cmd)
{
    struct view *v = view_of(rdp);
    const char *name = "surface bits";

    switch (cmd->bmp.codecID) {
    case RDP_CODEC_ID_NONE:
        name = "surface bits, uncompressed";
        break;
    case RDP_CODEC_ID_NSCODEC:
        name = "NSCodec";
        break;
    case RDP_CODEC_ID_REMOTEFX:
    case RDP_CODEC_ID_IMAGE_REMOTEFX:
        name = "RemoteFX";
        break;
    default:
        break;
    }
    count_codec(v, name);
    return v->surface_bits(rdp, cmd);
}

static BOOL on_bitmap_update(rdpContext *rdp, const BITMAP_UPDATE *update)
{
    struct view *v = view_of(rdp);

    count_codec(v, "bitmap");
    return v->bitmap_update(rdp, update);
}

/** Make the view's brightness of one rectangle again from the picture. */
static void luma_update(struct view *v, const rdpGdi *gdi, int x, int y, int w, int h)
{
    int right = x + w < v->width ? x + w : v->width;
    int bottom = y + h < v->height ? y + h : v->height;
    int i;

    x = x > 0 ? x : 0;
    for (y = y > 0 ? y : 0; y < bottom; y++) {
        const uint8_t *from = gdi->primary_buffer + (size_t)y * gdi->stride;
        uint8_t *to = v->luma + (size_t)y * (size_t)v->width;

        for (i = x; i < right; i++)
            to[i] = (uint8_t)((29 * from[4 * i] + 150 * from[4 * i + 1] + 77 * from[4 * i + 2]) >>
                              8);
    }
}

/** Copy the watched areas into a new shot. Returns 0, or -1 without memory. */
static int shot_make(const struct view *v, int64_t t, struct shot *s)
{
    size_t size = 0;
    uint8_t *to;
    int i;
    int y;

    memset(s, 0, sizeof(*s));
    for (i = 0; i < v->nwatch; i++)
        size += (size_t)v->watch[i].w * (size_t)v->watch[i].h;
    s->pixels = malloc(size);
    if (!s->pixels)
        return -1;
    s->t = t;
    to = s->pixels;
    for (i = 0; i < v->nwatch; i++) {
        const struct area *a = &v->watch[i];

        s->part[i].data = to;
        s->part[i].w = a->w;
        s->part[i].h = a->h;
        s->part[i].stride = a->w;
        for (y = 0; y < a->h; y++, to += a->w)
            memcpy(to, v->luma + (size_t)(a->y + y) * (size_t)v->width + a->x, (size_t)a->w);
    }
    return 0;
}

/** Nonzero when the watched areas still are what the last shot holds. */
static int shot_same(const struct view *v)
{
    const struct shot *last = &v->shots[v->nshots - 1];
    int i;
    int y;

    for (i = 0; i < v->nwatch; i++) {
        const struct area *a = &v->watch[i];

        for (y = 0; y < a->h; y++) {
            if (memcmp(last->part[i].data + (size_t)y * (size_t)a->w,
                       v->luma + (size_t)(a->y + y) * (size_t)v->width + a->x, (size_t)a->w) != 0)
                return 0;
        }
    }
    return 1;
}

/** Keep a shot of the watched areas, with the lock held. */
static void shot_add(struct view *v, int64_t t)
{
    if (v->nshots == v->room) {
        size_t room = v->room ? v->room * 2 : 64;
        struct shot *grown = realloc(v->shots, room * sizeof(*grown));

        if (!grown) {
            v->broken = 1;
            return;
        }
        v->shots = grown;
        v->room = room;
    }
    if (shot_make(v, t, &v->shots[v->nshots]) != 0) {
        v->broken = 1;
        return;
    }
    v->nshots++;
}

static BOOL on_begin_paint(rdpContext *rdp)
{
    HGDI_WND hwnd = rdp->gdi->primary->hdc->hwnd;

    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

/**
 * The library has decoded an update: with the graphics pipeline a whole
 * frame, otherwise one command's rectangle. This is the time its picture
 * counts as visible.
 */
static BOOL on_end_paint(rdpContext *rdp)
{
    struct view *v = view_of(rdp);
    rdpGdi *gdi = rdp->gdi;
    HGDI_WND hwnd = gdi->primary->hdc->hwnd;
    int64_t t = view_now();
    int i;

    if (hwnd->invalid->null)
        return TRUE;
    pthread_mutex_lock(&v->lock);
    for (i = 0; i < hwnd->ninvalid; i++) {
        const GDI_RGN *r = &hwnd->cinvalid[i];

        luma_update(v, gdi, r->x, r->y, r->w, r->h);
    }
    v->updates++;
    if (v->nwatch && !v->broken && !shot_same(v))
        shot_add(v, t);
    pthread_cond_broadcast(&v->changed);
    pthread_mutex_unlock(&v->lock);
    return TRUE;
}

/** Take the desktop's size from FreeRDP's picture. Returns 0 or -1. */
static int size_set(struct view *v, const rdpGdi *gdi)
{
    uint8_t *luma = calloc((size_t)gdi->width, (size_t)gdi->height);

    if (!luma)
        return -1;
    pthread_mutex_lock(&v->lock);
    free(v->luma);
    v->luma = luma;
    v->width = gdi->width;
    v->height = gdi->height;
    if (v->nwatch)
        v->broken = 1;
    v->nwatch = 0;
    pthread_mutex_unlock(&v->lock);
    return 0;
}

static BOOL on_resize(rdpContext *rdp)
{
    const rdpSettings *set = rdp->settings;

    if (!gdi_resize(rdp->gdi, freerdp_settings_get_uint32(set, FreeRDP_DesktopWidth),
                    freerdp_settings_get_uint32(set, FreeRDP_DesktopHeight)))
        return FALSE;
    return size_set(view_of(rdp), rdp->gdi) == 0;
}

static void on_channel(void *arg, const ChannelConnectedEventArgs *e)
{
    struct view *v = view_of(arg);

    freerdp_client_OnChannelConnectedEventHandler(arg, e);
    if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) {
        RdpgfxClientContext *gfx = e->pInterface;

        v->gfx_command = gfx->SurfaceCommand;
        gfx->SurfaceCommand = on_gfx_command;
    }
}

static BOOL on_pre_connect(freerdp *instance)
{
    wPubSub *events = instance->context->pubSub;

    return PubSub_SubscribeChannelConnected(events, on_channel) >= 0 &&
           PubSub_SubscribeChannelDisconnected(
               events, freerdp_client_OnChannelDisconnectedEventHandler) >= 0;
}

static BOOL on_post_connect(freerdp *instance)
{
    rdpContext *rdp = instance->context;
    struct view *v = view_of(rdp);
    rdpUpdate *update = rdp->update;

    if (!gdi_init(instance, PIXEL_FORMAT_BGRX32))
        return FALSE;
    v->surface_bits = update->SurfaceBits;
    v->bitmap_update = update->BitmapUpdate;
    update->SurfaceBits = on_surface_bits;
    update->BitmapUpdate = on_bitmap_update;
    update->BeginPaint = on_begin_paint;
    update->EndPaint = on_end_paint;
    update->DesktopResize = on_resize;
    return size_set(v, rdp->gdi) == 0;
}

static void on_post_disconnect(freerdp *instance)
{
    gdi_free(instance);
}

static BOOL client_new(freerdp *instance, rdpContext *rdp)
{
    (void)rdp;
    instance->PreConnect = on_pre_connect;
    instance->PostConnect = on_post_connect;
    instance->PostDisconnect = on_post_disconnect;
    instance->AuthenticateEx = client_cli_authenticate_ex;
    instance->VerifyCertificateEx = client_cli_verify_certificate_ex;
    instance->VerifyChangedCertificateEx = client_cli_verify_changed_certificate_ex;
    return TRUE;
}

/** The connection's own thread: FreeRDP's events until it ends. */
static void *connection(void *arg)
{
    struct view *v = arg;
    HANDLE handles[MAXIMUM_WAIT_OBJECTS];

    while (!freerdp_shall_disconnect_context(v->rdp)) {
        DWORD count = freerdp_get_event_handles(v->rdp, handles, MAXIMUM_WAIT_OBJECTS);

        if (count == 0 || WaitForMultipleObjects(count, handles, FALSE, INFINITE) == WAIT_FAILED ||
            !freerdp_check_event_handles(v->rdp))
            break;
    }
    pthread_mutex_lock(&v->lock);
    v->ended = 1;
    pthread_cond_broadcast(&v->changed);
    pthread_mutex_unlock(&v->lock);
    return NULL;
}

/**
 * Wait on `changed` until the time `t` of view_now, with the lock held. It may
 * return sooner, so the caller looks at the clock again.
 */
static void wait_until(struct view *v, int64_t t)
{
    struct timespec ts;
#ifdef __APPLE__
    /* The Mac's condition waits by the real-time clock, or for an interval. */
    int64_t left = t - view_now();

    if (left <= 0)
        return;
    ts.tv_sec = left / 1000000000;
    ts.tv_nsec = left % 1000000000;
    pthread_cond_timedwait_relative_np(&v->changed, &v->lock, &ts);
#else
    ts.tv_sec = t / 1000000000;
    ts.tv_nsec = t % 1000000000;
    pthread_cond_timedwait(&v->changed, &v->lock, &ts);
#endif
}

/** Wait for the first picture. Returns 0 or -1. */
static int first_picture(struct view *v)
{
    int64_t limit = view_now() + FIRST_PICTURE;
    int shown;

    pthread_mutex_lock(&v->lock);
    while (!v->updates && !v->ended && view_now() < limit)
        wait_until(v, limit);
    shown = v->updates != 0 && !v->ended;
    pthread_mutex_unlock(&v->lock);
    return shown ? 0 : -1;
}

/** Make the view and its locks, with no connection. NULL without memory. */
static struct view *view_make(void)
{
    struct view *v = calloc(1, sizeof(*v));
    pthread_condattr_t attr;

    if (!v)
        return NULL;
    pthread_mutex_init(&v->lock, NULL);
    pthread_condattr_init(&attr);
#ifndef __APPLE__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&v->changed, &attr);
    pthread_condattr_destroy(&attr);
    return v;
}

struct view *view_open(int argc, char **argv)
{
    RDP_CLIENT_ENTRY_POINTS entry = {0};
    struct view *v = view_make();
    int status;

    if (!v) {
        fprintf(stderr, "view: out of memory\n");
        return NULL;
    }
    /* FreeRDP logs to standard output, where the figures go. */
    setenv("WLOG_LEVEL", "OFF", 0);
    entry.Size = sizeof(entry);
    entry.Version = RDP_CLIENT_INTERFACE_VERSION;
    entry.ContextSize = sizeof(struct context);
    entry.ClientNew = client_new;
    v->rdp = freerdp_client_context_new(&entry);
    if (!v->rdp) {
        fprintf(stderr, "view: FreeRDP gave no context\n");
        view_close(v);
        return NULL;
    }
    ((struct context *)v->rdp)->view = v;
    status = freerdp_client_settings_parse_command_line(v->rdp->settings, argc, argv, FALSE);
    if (status) {
        freerdp_client_settings_command_line_status_print(v->rdp->settings, status, argc, argv);
        view_close(v);
        return NULL;
    }
    if (!freerdp_connect(v->rdp->instance)) {
        fprintf(stderr, "view: not connected: %s\n",
                freerdp_get_last_error_string(freerdp_get_last_error(v->rdp)));
        view_close(v);
        return NULL;
    }
    v->running = pthread_create(&v->thread, NULL, connection, v) == 0;
    if (!v->running || first_picture(v) != 0) {
        fprintf(stderr, "view: the server sent no picture\n");
        view_close(v);
        return NULL;
    }
    return v;
}

void view_close(struct view *view)
{
    if (!view)
        return;
    if (view->running) {
        freerdp_abort_connect_context(view->rdp);
        pthread_join(view->thread, NULL);
    }
    if (view->rdp) {
        freerdp_disconnect(view->rdp->instance);
        freerdp_client_context_free(view->rdp);
    }
    shots_free(view->shots, view->nshots);
    free(view->luma);
    pthread_cond_destroy(&view->changed);
    pthread_mutex_destroy(&view->lock);
    free(view);
}

void view_facts(struct view *view, struct view_facts *facts)
{
    UINT64 in = 0;
    UINT64 out = 0;
    UINT64 packets_in = 0;
    UINT64 packets_out = 0;

    memset(facts, 0, sizeof(*facts));
    freerdp_get_stats(view->rdp->rdp, &in, &out, &packets_in, &packets_out);
    facts->bytes_in = in;
    facts->bytes_out = out;
    facts->client = "FreeRDP " FREERDP_VERSION_FULL;
    facts->transport =
        freerdp_settings_get_bool(view->rdp->settings, FreeRDP_SupportMultitransportUdp)
            ? "tcp, udp offered"
            : "tcp";
    pthread_mutex_lock(&view->lock);
    facts->width = view->width;
    facts->height = view->height;
    facts->ncodecs = view->ncodecs;
    memcpy(facts->codec, view->codec, sizeof(facts->codec));
    pthread_mutex_unlock(&view->lock);
}

int view_watch(struct view *view, const struct area *areas, int count)
{
    int status = 0;
    int i;

    pthread_mutex_lock(&view->lock);
    shots_free(view->shots, view->nshots);
    view->shots = NULL;
    view->nshots = 0;
    view->room = 0;
    view->broken = 0;
    for (i = 0; i < count; i++) {
        const struct area *a = &areas[i];

        if (a->x < 0 || a->y < 0 || a->w < 1 || a->h < 1 || a->x + a->w > view->width ||
            a->y + a->h > view->height)
            status = -1;
        view->watch[i] = *a;
    }
    view->nwatch = status == 0 ? count : 0;
    if (view->nwatch)
        shot_add(view, view_now());
    pthread_mutex_unlock(&view->lock);
    return status;
}

int view_change(struct view *view, int64_t limit)
{
    int64_t end = view_now() + limit;
    int status;

    pthread_mutex_lock(&view->lock);
    while (view->nshots < 2 && !view->ended && !view->broken && view_now() < end)
        wait_until(view, end);
    status = view->ended || view->broken ? -1 : view->nshots < 2;
    pthread_mutex_unlock(&view->lock);
    return status;
}

int view_rest(struct view *view, int64_t quiet, int64_t limit)
{
    int64_t start = view_now();
    int status;

    pthread_mutex_lock(&view->lock);
    for (;;) {
        int64_t now = view_now();
        int64_t last = start;

        if (view->nshots && view->shots[view->nshots - 1].t > last)
            last = view->shots[view->nshots - 1].t;
        if (view->ended || view->broken) {
            status = -1;
            break;
        }
        if (now >= last + quiet) {
            status = 0;
            break;
        }
        if (now >= start + limit) {
            status = 1;
            break;
        }
        wait_until(view, last + quiet < start + limit ? last + quiet : start + limit);
    }
    pthread_mutex_unlock(&view->lock);
    return status;
}

int view_until(struct view *view, int64_t t)
{
    int ended;

    pthread_mutex_lock(&view->lock);
    while (!view->ended && view_now() < t)
        wait_until(view, t);
    ended = view->ended;
    pthread_mutex_unlock(&view->lock);
    return ended ? -1 : 0;
}

struct shot *view_take(struct view *view, size_t *count)
{
    struct shot *shots;

    pthread_mutex_lock(&view->lock);
    shots = view->shots;
    *count = view->nshots;
    view->shots = NULL;
    view->nshots = 0;
    view->room = 0;
    view->nwatch = 0;
    if (view->broken || view->ended) {
        shots_free(shots, *count);
        shots = NULL;
        *count = 0;
    }
    pthread_mutex_unlock(&view->lock);
    return shots;
}

void shots_free(struct shot *shots, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++)
        free(shots[i].pixels);
    free(shots);
}

/** The scancode of a key on a US keyboard, or 0. */
static UINT32 scancode(char key)
{
    static const UINT32 letters[26] = {
        RDP_SCANCODE_KEY_A, RDP_SCANCODE_KEY_B, RDP_SCANCODE_KEY_C, RDP_SCANCODE_KEY_D,
        RDP_SCANCODE_KEY_E, RDP_SCANCODE_KEY_F, RDP_SCANCODE_KEY_G, RDP_SCANCODE_KEY_H,
        RDP_SCANCODE_KEY_I, RDP_SCANCODE_KEY_J, RDP_SCANCODE_KEY_K, RDP_SCANCODE_KEY_L,
        RDP_SCANCODE_KEY_M, RDP_SCANCODE_KEY_N, RDP_SCANCODE_KEY_O, RDP_SCANCODE_KEY_P,
        RDP_SCANCODE_KEY_Q, RDP_SCANCODE_KEY_R, RDP_SCANCODE_KEY_S, RDP_SCANCODE_KEY_T,
        RDP_SCANCODE_KEY_U, RDP_SCANCODE_KEY_V, RDP_SCANCODE_KEY_W, RDP_SCANCODE_KEY_X,
        RDP_SCANCODE_KEY_Y, RDP_SCANCODE_KEY_Z};

    if (key >= 'a' && key <= 'z')
        return letters[key - 'a'];
    return key == '\n' ? RDP_SCANCODE_RETURN : 0;
}

int64_t view_key(struct view *view, char key)
{
    rdpInput *input = view->rdp->input;
    UINT32 code = scancode(key);
    int64_t t = view_now();

    if (!code || !freerdp_input_send_keyboard_event_ex(input, TRUE, FALSE, code) ||
        !freerdp_input_send_keyboard_event_ex(input, FALSE, FALSE, code))
        return -1;
    return t;
}

/** Send one pointer event. */
static int64_t pointer(struct view *view, unsigned flags, int x, int y)
{
    int64_t t = view_now();

    if (!freerdp_input_send_mouse_event(view->rdp->input, (UINT16)flags, (UINT16)x, (UINT16)y))
        return -1;
    return t;
}

int64_t view_move(struct view *view, int x, int y)
{
    return pointer(view, PTR_FLAGS_MOVE, x, y);
}

int64_t view_button(struct view *view, int x, int y, int down)
{
    return pointer(view, PTR_FLAGS_BUTTON1 | (down ? PTR_FLAGS_DOWN : 0u), x, y);
}

int64_t view_wheel(struct view *view, int x, int y, int down)
{
    /* A notch is 120, in nine bits of two's complement. */
    unsigned turn = down ? PTR_FLAGS_WHEEL_NEGATIVE | (0x100u - 120u) : 120u;

    return pointer(view, PTR_FLAGS_WHEEL | turn, x, y);
}

uint8_t *view_colour(struct view *view, int *width, int *height)
{
    const rdpGdi *gdi = view->rdp->gdi;
    uint8_t *rgb;
    int x;
    int y;

    pthread_mutex_lock(&view->lock);
    rgb = malloc((size_t)view->width * (size_t)view->height * 3);
    for (y = 0; rgb && y < view->height; y++) {
        const uint8_t *from = gdi->primary_buffer + (size_t)y * gdi->stride;
        uint8_t *to = rgb + (size_t)y * (size_t)view->width * 3;

        for (x = 0; x < view->width; x++, from += 4, to += 3) {
            to[0] = from[2];
            to[1] = from[1];
            to[2] = from[0];
        }
    }
    *width = view->width;
    *height = view->height;
    pthread_mutex_unlock(&view->lock);
    return rgb;
}
