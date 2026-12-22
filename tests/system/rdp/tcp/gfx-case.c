/*
 * gfx-case.c: which encoder codes a connection's frames after one fails,
 * through the server's own rdp/graphics/gfx.c.
 *
 * Usage: gfx-case
 *
 * The encoders of rdp_encoders are the case's: `gpu`, and after it `cpu`,
 * which some cases have refuse every picture, so that FreeRDP's coder over
 * OpenH264 stands in for it. Each opens or refuses and codes or fails as it
 * is told. The client is a graphics channel that keeps what each frame's
 * command says, and the time is the case's own, a step for each picture. In
 * every case a picture that failed is sent again until it goes, and one from
 * another encoder than the last must be an IDR of the whole desktop, since
 * the client can decode no other. Each case prints `gfx-case: pass: NAME` or
 * `gfx-case: fail: NAME: DETAIL`, and the exit status is 0 when every case
 * passed and 1 otherwise.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/codec/h264.h>
#include <freerdp/settings.h>

#include "conn.h"

#define SECOND 1000000000ULL
#define FRAME  (SECOND / 30)

/* The desktop's sides, and the wider one's after a resize. */
#define WIDTH  64
#define HEIGHT 64
#define WIDER  128

/* The most log lines and tries that a case keeps. */
#define KEEP 64

/** One of the case's encoders, and what it is told to do. */
struct fake {
    struct rdp_encoder base;
    int refuse; /* the calls of open() still to fail, -1 for all */
    int fail;   /* the pictures still to fail, -1 for all */
    int opened;
    int fresh;         /* nothing is coded since it opened */
    int opens;         /* the calls of open() so far, */
    uint64_t at[KEEP]; /* and when the first of them came */
};

static struct fake gpu, cpu;
static uint64_t clock_ns;
static char lines[KEEP][120]; /* the connection's log */
static int nlines;
static char why[200];

/* What the client's channel was given last. */
static struct {
    const void *by; /* the encoder, or NULL for FreeRDP's coder */
    int key;        /* an IDR */
    int whole;      /* its regions cover the desktop */
    int frames;     /* the frames so far */
} client;

/** Count one call that is to fail, and say whether this one is. */
static int told(int *left)
{
    if (*left > 0)
        return (*left)--;
    return *left;
}

/** Open the encoder `e`, unless it is told to refuse. */
static int fake_open(struct fake *e, const struct rdp_encoder_ops *ops, struct rdp_encoder **out)
{
    if (e->opens < KEEP)
        e->at[e->opens] = clock_ns;
    e->opens++;
    if (told(&e->refuse))
        return -ENOTSUP;
    e->base.ops = ops;
    e->opened++;
    e->fresh = 1;
    *out = &e->base;
    return 0;
}

/** Give a picture's NAL unit, an IDR when one is due, or fail as told. */
static int fake_encode(struct rdp_encoder *enc, const struct rdp_frame *f, unsigned flags,
                       struct rdp_encoded *out)
{
    static const uint8_t idr[] = {0, 0, 0, 1, 0x65}, other[] = {0, 0, 0, 1, 0x41};
    struct fake *e = (struct fake *)enc;

    (void)f;
    memset(out, 0, sizeof(*out));
    if (told(&e->fail))
        return -ENOMEM;
    out->keyframe = e->fresh || (flags & RDP_ENCODE_KEYFRAME);
    out->nstreams = 1;
    out->stream[0].data = out->keyframe ? idr : other;
    out->stream[0].size = sizeof(idr);
    /* Coarse, so that the connection would sharpen the picture. */
    out->qp = RDP_SHARP_QP + 10;
    e->fresh = 0;
    return 0;
}

/** Take a new rate, which changes nothing here. */
static int fake_rate(struct rdp_encoder *enc, uint32_t bitrate, uint32_t fps)
{
    (void)enc;
    (void)bitrate;
    (void)fps;
    return 0;
}

/** Close an encoder, which must be open. */
static void fake_close(struct rdp_encoder *enc)
{
    ((struct fake *)enc)->opened--;
}

static int gpu_open(const struct rdp_encoder_config *config, struct rdp_encoder **out);
static int cpu_open(const struct rdp_encoder_config *config, struct rdp_encoder **out);

static const struct rdp_encoder_ops gpu_ops = {"gpu", gpu_open, fake_encode, fake_rate, fake_close};
static const struct rdp_encoder_ops cpu_ops = {"cpu", cpu_open, fake_encode, fake_rate, fake_close};

/* The server's list, which this one replaces. */
const struct rdp_encoder_ops *const rdp_encoders[] = {&gpu_ops, &cpu_ops, NULL};

/** Open `gpu`. */
static int gpu_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    (void)config;
    return fake_open(&gpu, &gpu_ops, out);
}

/** Open `cpu`. */
static int cpu_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    (void)config;
    return fake_open(&cpu, &cpu_ops, out);
}

/* What gfx.c takes from the rest of the connection. */

/** The case's own time. */
uint64_t conn_now_ns(void)
{
    return clock_ns;
}

/** Keep a line of the connection's log. */
void conn_log(struct conn *c, const char *fmt, ...)
{
    va_list ap;

    (void)c;
    va_start(ap, fmt);
    if (nlines < KEEP)
        vsnprintf(lines[nlines], sizeof(lines[0]), fmt, ap);
    va_end(ap);
    nlines++;
}

/** The case lends its frames for good, so none is given back early. */
void conn_prefetch_frame(void *opaque)
{
    (void)opaque;
}

/** The line is never blocked. */
int link_blocked(struct conn *c)
{
    (void)c;
    return 0;
}

/** The client says nothing. */
int link_heard(struct conn *c, uint32_t channel)
{
    (void)c;
    (void)channel;
    return 0;
}

/** The client's side of a command that only makes or moves surfaces. */
static UINT take_reset(RdpgfxServerContext *ctx, const RDPGFX_RESET_GRAPHICS_PDU *pdu)
{
    (void)ctx;
    (void)pdu;
    return CHANNEL_RC_OK;
}

/** The same of a surface's creation. */
static UINT take_create(RdpgfxServerContext *ctx, const RDPGFX_CREATE_SURFACE_PDU *pdu)
{
    (void)ctx;
    (void)pdu;
    return CHANNEL_RC_OK;
}

/** The same of a surface's end. */
static UINT take_delete(RdpgfxServerContext *ctx, const RDPGFX_DELETE_SURFACE_PDU *pdu)
{
    (void)ctx;
    (void)pdu;
    return CHANNEL_RC_OK;
}

/** The same of a surface's place. */
static UINT take_map(RdpgfxServerContext *ctx, const RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU *pdu)
{
    (void)ctx;
    (void)pdu;
    return CHANNEL_RC_OK;
}

/** Whether an Annex B stream holds an IDR picture's slice. */
static int has_idr(const BYTE *p, UINT32 n)
{
    UINT32 i;

    for (i = 0; i + 3 < n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == 5)
            return 1;
    return 0;
}

/** Take a frame: who coded it, whether it is an IDR and what it covers. */
static UINT take_frame(RdpgfxServerContext *ctx, const RDPGFX_SURFACE_COMMAND *cmd,
                       const RDPGFX_START_FRAME_PDU *start, const RDPGFX_END_FRAME_PDU *end)
{
    const RDPGFX_AVC420_BITMAP_STREAM *s = cmd->extra;
    const struct conn *c = ctx->custom;
    uint64_t area = 0;
    UINT32 i;

    (void)start;
    (void)end;
    for (i = 0; i < s->meta.numRegionRects; i++) {
        const RECTANGLE_16 *r = &s->meta.regionRects[i];

        area += (uint64_t)(r->right - r->left) * (r->bottom - r->top);
    }
    client.by = c->graphics.hw;
    client.key = has_idr(s->data, s->length);
    client.whole = area == (uint64_t)cmd->width * cmd->height;
    client.frames++;
    return CHANNEL_RC_OK;
}

/** A connection with its client, and the desktop it shows. */
struct bench {
    struct conn c;
    RdpgfxServerContext gfx;
    struct rdp_frame f;
    uint8_t pixels[HEIGHT][WIDER * 4];
};

/** Say why a case failed; returns -1. */
static int fail(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    return -1;
}

/** Start a connection that has agreed on AVC420, with every encoder well. */
static int start(struct bench *b)
{
    struct graphics *g = &b->c.graphics;

    memset(b, 0, sizeof(*b));
    memset(&gpu, 0, sizeof(gpu));
    memset(&cpu, 0, sizeof(cpu));
    memset(&client, 0, sizeof(client));
    nlines = 0;
    clock_ns = 1000 * SECOND;
    b->c.ctx.settings = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
    if (!b->c.ctx.settings ||
        !freerdp_settings_set_bool(b->c.ctx.settings, FreeRDP_SupportGraphicsPipeline, TRUE))
        return fail("no settings");
    b->gfx.custom = &b->c;
    b->gfx.ResetGraphics = take_reset;
    b->gfx.CreateSurface = take_create;
    b->gfx.DeleteSurface = take_delete;
    b->gfx.MapSurfaceToOutput = take_map;
    b->gfx.SurfaceFrameCommand = take_frame;
    g->gfx = &b->gfx;
    g->gfx_opened = g->caps_confirmed = 1;
    g->codec = CODEC_AVC420;
    g->surface_id = 1;
    g->fps = 30;
    g->in_flight_max = 2;
    b->f.kind = RDP_FRAME_MEMORY;
    b->f.format = RDP_FORMAT_XRGB8888;
    b->f.fence_fd = -1;
    b->f.data = &b->pixels[0][0];
    b->f.stride = sizeof(b->pixels[0]);
    b->f.width = WIDTH;
    b->f.height = HEIGHT;
    return 0;
}

/** End a connection and check that no encoder outlives it. */
static int stop(struct bench *b, int rc)
{
    struct graphics *g = &b->c.graphics;

    if (g->hw)
        g->hw->ops->close(g->hw);
    h264_context_free(g->h264);
    freerdp_settings_free(b->c.ctx.settings);
    if (rc == 0 && (gpu.opened || cpu.opened))
        return fail("an encoder was left open");
    return rc;
}

/**
 * Change a corner of the desktop and send it, a `step` of time after the
 * last and again a frame later until it goes; a `pass` asks for the picture
 * to be sharpened. A picture from another encoder than the last one's, or
 * the first, must be an IDR of the whole desktop.
 */
static int picture(struct bench *b, uint64_t step, int pass)
{
    const void *by = client.by;
    const int frames = client.frames;
    int i, x, y, rc;

    for (y = 0; y < 16; y++)
        for (x = 0; x < 64; x++)
            b->pixels[y][x] = (uint8_t)(b->pixels[y][x] * 5 + x + y + 1);
    b->f.ndamage = 1;
    b->f.damage[0] = (struct rdp_rect){0, 0, 16, 16};
    clock_ns += step;
    for (i = 0; client.frames == frames; i++) {
        if (i == 10)
            return fail("a picture was not sent in %d tries", i);
        if (i)
            clock_ns += FRAME;
        b->f.seq++;
        rc = video_send(&b->c, &b->f, pass);
        if (rc < 0 && rc != -EAGAIN)
            return fail("the connection ended: %s", strerror(-rc));
    }
    if ((!frames || by != client.by) && !(client.key && client.whole))
        return fail("the first picture from another encoder is %s",
                    client.key ? "not whole" : "no IDR");
    return 0;
}

/** Send `n` pictures, each of which `by` must code. */
static int pictures(struct bench *b, int n, uint64_t step, const struct fake *by)
{
    while (n-- > 0) {
        if (picture(b, step, 0) < 0)
            return -1;
        if (client.by != by)
            return fail("a picture was coded by %s", client.by == &gpu   ? "gpu"
                                                     : client.by == &cpu ? "cpu"
                                                                         : "FreeRDP's coder");
    }
    return 0;
}

/** Send pictures until `gpu` codes one, for `most` at the longest, and give
 * the time that took. */
static int until_gpu(struct bench *b, uint64_t step, uint64_t most, uint64_t *took)
{
    const uint64_t from = clock_ns;

    do {
        if (picture(b, step, 0) < 0)
            return -1;
        if (clock_ns - from > most)
            return fail("gpu did not code again within %d s", (int)(most / SECOND));
    } while (client.by != &gpu);
    *took = clock_ns - from;
    return 0;
}

/** Check that the log since line `from` is `n` lines, which begin as given. */
static int logged(int from, int n, const char *const *want)
{
    int i;

    for (i = 0; i < n; i++)
        if (from + i >= nlines || strncmp(lines[from + i], want[i], strlen(want[i])) != 0)
            return fail("the log says \"%s\", not \"%s\"", from + i < nlines ? lines[from + i] : "",
                        want[i]);
    if (nlines != from + n)
        return fail("the log says \"%s\" too", lines[from + n < KEEP ? from + n : KEEP - 1]);
    return 0;
}

/** One picture fails: software codes it, and `gpu` is back soon after. */
static int passing_error(struct bench *b)
{
    static const char *const log[] = {"frames coded by gpu",
                                      "encoder gpu failed: Cannot allocate memory",
                                      "frames coded by software (OpenH264)", "frames coded by gpu"};
    uint64_t took;

    cpu.refuse = -1;
    if (pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    gpu.fail = 1;
    if (pictures(b, 1, FRAME, NULL) < 0 || until_gpu(b, FRAME, 10 * SECOND, &took) < 0 ||
        pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    return logged(0, 4, log);
}

/**
 * `gpu` fails for good, at every picture or, when `refused`, at every open:
 * the tries come ever further apart up to a bound, and the log is still.
 * Then it is well again, and a failure after it has coded for some minutes
 * is met by the short wait of the first.
 */
static int lasting_error(struct bench *b, int refused)
{
    static const char *const log[] = {"frames coded by gpu", "encoder gpu failed",
                                      "frames coded by cpu"};
    static const char *const back[] = {"frames coded by gpu", "encoder gpu failed",
                                       "frames coded by cpu", "frames coded by gpu"};
    uint64_t gap = 0, first = 0, before = 0, took;
    int i;

    if (pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    gpu.fail = refused ? 1 : -1;
    if (pictures(b, 1, FRAME, &cpu) < 0)
        return -1;
    if (refused)
        gpu.refuse = -1;
    first = clock_ns;
    if (pictures(b, 6000, SECOND / 10, &cpu) < 0)
        return -1;
    if (gpu.opens < 5 || gpu.opens >= KEEP)
        return fail("gpu was opened %d times in ten minutes", gpu.opens);
    for (i = 1; i < gpu.opens; i++, before = gap) {
        gap = gpu.at[i] - (i == 1 ? first : gpu.at[i - 1]);
        if (i == 1)
            first = gap;
        if (gap + SECOND / 5 < before)
            return fail("try %d came sooner than the one before it", i);
    }
    if (gap < 4 * first)
        return fail("the last wait is %d ms, after a first of %d", (int)(gap / 1000000),
                    (int)(first / 1000000));
    /* The bound: the last two waits are one. */
    before = gpu.at[gpu.opens - 2] - gpu.at[gpu.opens - 3];
    if (gap > before + SECOND / 5)
        return fail("the waits still grow after ten minutes");
    if (logged(0, 3, log) < 0)
        return -1;
    /* A fallback that codes is kept open while gpu refuses. */
    if (refused && cpu.opens != 1)
        return fail("cpu was opened %d times", cpu.opens);

    gpu.fail = gpu.refuse = 0;
    nlines = 0;
    if (until_gpu(b, SECOND / 10, gap + SECOND, &took) < 0 ||
        pictures(b, 1800, SECOND / 10, &gpu) < 0)
        return -1;
    gpu.fail = 1;
    if (pictures(b, 1, FRAME, &cpu) < 0 || until_gpu(b, SECOND / 10, first + SECOND, &took) < 0)
        return -1;
    return logged(0, 4, back);
}

/** Every picture `gpu` is given fails. */
static int lasting_pictures(struct bench *b)
{
    return lasting_error(b, 0);
}

/** `gpu` does not open again. */
static int lasting_refusals(struct bench *b)
{
    return lasting_error(b, 1);
}

/** `gpu` never opens: it is tried a few times, and then left alone. */
static int never_opened(struct bench *b)
{
    int opens;

    cpu.refuse = -1;
    gpu.refuse = -1;
    if (pictures(b, 600, SECOND / 2, NULL) < 0)
        return -1;
    opens = gpu.opens;
    if (pictures(b, 3600, SECOND, NULL) < 0)
        return -1;
    if (gpu.opens != opens)
        return fail("gpu was tried %d times in the hour after the first five minutes",
                    gpu.opens - opens);
    return 0;
}

/** `gpu` refuses once, at the connection's start: it codes soon after. */
static int refused_at_first(struct bench *b)
{
    uint64_t took;

    gpu.refuse = 1;
    return pictures(b, 1, FRAME, &cpu) < 0 ? -1 : until_gpu(b, FRAME, 10 * SECOND, &took);
}

/** The time for `gpu` comes with a pass: its picture is an IDR all the same. */
static int back_at_pass(struct bench *b)
{
    int i;

    if (pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    gpu.fail = 1;
    if (pictures(b, 1, FRAME, &cpu) < 0)
        return -1;
    for (i = 0; client.by != &gpu; i++) {
        if (i == 300)
            return fail("gpu did not code again within %d passes", i);
        if (picture(b, FRAME, 1) < 0)
            return -1;
    }
    return 0;
}

/** A resize opens `gpu` at once, and one that finds it refusing, soon after. */
static int resize(struct bench *b)
{
    uint64_t took;

    if (pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    gpu.fail = -1;
    if (pictures(b, 600, SECOND / 10, &cpu) < 0)
        return -1;
    gpu.fail = 0;
    b->f.width = WIDER;
    if (pictures(b, 5, FRAME, &gpu) < 0)
        return -1;
    gpu.refuse = 1;
    b->f.width = WIDTH;
    return pictures(b, 1, FRAME, &cpu) < 0 ? -1 : until_gpu(b, SECOND / 10, 120 * SECOND, &took);
}

int main(void)
{
    static const struct {
        const char *name;
        int (*run)(struct bench *b);
    } cases[] = {
        {"passing-error", passing_error},
        {"lasting-pictures", lasting_pictures},
        {"lasting-refusals", lasting_refusals},
        {"never-opened", never_opened},
        {"refused-at-first", refused_at_first},
        {"back-at-pass", back_at_pass},
        {"resize", resize},
    };
    static struct bench b;
    int fails = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int rc = start(&b);

        rc = stop(&b, rc < 0 ? rc : cases[i].run(&b));
        if (rc == 0)
            printf("gfx-case: pass: %s\n", cases[i].name);
        else
            printf("gfx-case: fail: %s: %s\n", cases[i].name, why);
        fails += rc != 0;
        why[0] = '\0';
    }
    return fails ? 1 : 0;
}
