/*
 * consumer.c: a ScreenCast consumer of the desktop portal that counts the
 * frames PipeWire delivers, records each buffer's type and reads the moving
 * pattern's step from each frame.
 *
 *   consumer [-i | -m] [-n FRAMES] [-r RENDER_NODE]
 *
 * It asks the portal on the session bus for a ScreenCast session of one
 * monitor (CreateSession, SelectSources, Start), takes the PipeWire node that
 * Start gives and the connection that OpenPipeWireRemote gives, and connects
 * an input stream to that node on that connection. The stream offers every
 * 8-bit RGB format both as DMA-BUF, with the modifiers that EGL reports for
 * the render node RENDER_NODE (the first /dev/dri/renderD* that opens) and
 * the implicit modifier, and in memory. A format for which EGL reports no
 * modifier, as on virgl, is offered in memory alone, or with -i as DMA-BUF
 * with the implicit modifier alone and in memory, as OBS Studio offers it;
 * every format is offered in memory alone with -m, or when EGL cannot import
 * DMA-BUFs there. It reads each buffer as PipeWire delivers it, before any
 * conversion: a DMA-BUF through an EGL image, sampled by OpenGL ES into a
 * small framebuffer, a memory buffer directly, once its one plane is found
 * to hold every byte the reading takes. After FRAMES frames (60) it closes
 * the session and prints the result. Its lines:
 *
 *   consumer: portal: ScreenCast version V
 *   consumer: portal: stream node N size WxH
 *   consumer: offer: FORMAT dmabuf modifiers N | FORMAT dmabuf none
 *   consumer: offer: memory
 *   consumer: format: FORMAT WxH modifier 0xMOD [unfixed of N] | none
 *   consumer: buffers: dmabuf | memory
 *   consumer: buffer: unread, TYPE: WHY
 *   consumer: frame I: type TYPE, step S | none, votes V, others O
 *   consumer: result: pass|fail: frames N, advancing A, TYPE COUNT...,
 *       negotiations N, seconds S, rate R
 *
 * A format line is printed when the format differs from the last one; the
 * negotiations count every format the stream was given, so a producer and a
 * consumer that never agree show as a count that grows without frames.
 * An unread memory buffer, whose planes, stride or chunk WHY names, counts
 * as a frame whose step was not read.
 * TYPE is the buffer's spa_data.type: MemPtr, MemFd or DmaBuf. S is the
 * monotonic time from the first frame to the last, and R the frames after the
 * first divided by S, the rate at which frames reached the consumer. A frame
 * advances when its step was read and is later than the last frame's. The
 * result passes when FRAMES frames came and every one advanced; the status
 * is 0 then, 1 when it fails, and 2 for a usage error. It sets no time limit
 * of its own; its caller stops it with SIGTERM, which prints the result of
 * the frames so far.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/utils/result.h>

#include "pattern.h"

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define MOD_INVALID 0x00ffffffffffffffULL
#define MOD_LINEAR  0ULL

#define PORTAL      "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST  "org.freedesktop.portal.ScreenCast"

/* The formats offered: PipeWire's name, DRM's code and the byte layout. */
static const struct format {
    uint32_t spa;
    uint32_t drm;
    const char *name;
    int blue_first; /* the colour bytes are B, G, R */
    int skip;       /* bytes before the colour bytes */
} formats[] = {
    {SPA_VIDEO_FORMAT_BGRx, FOURCC('X', 'R', '2', '4'), "BGRx", 1, 0},
    {SPA_VIDEO_FORMAT_BGRA, FOURCC('A', 'R', '2', '4'), "BGRA", 1, 0},
    {SPA_VIDEO_FORMAT_RGBx, FOURCC('X', 'B', '2', '4'), "RGBx", 0, 0},
    {SPA_VIDEO_FORMAT_RGBA, FOURCC('A', 'B', '2', '4'), "RGBA", 0, 0},
    {SPA_VIDEO_FORMAT_xRGB, FOURCC('B', 'X', '2', '4'), "xRGB", 0, 1},
    {SPA_VIDEO_FORMAT_ARGB, FOURCC('B', 'A', '2', '4'), "ARGB", 0, 1},
    {SPA_VIDEO_FORMAT_xBGR, FOURCC('R', 'X', '2', '4'), "xBGR", 1, 1},
    {SPA_VIDEO_FORMAT_ABGR, FOURCC('R', 'A', '2', '4'), "ABGR", 1, 1},
};
#define NFORMATS      (sizeof(formats) / sizeof(formats[0]))
#define MAX_MODIFIERS 64

static struct {
    EGLDisplay dpy;
    EGLContext ctx;
    struct gbm_device *gbm;
    int fd;
    PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
    GLuint program, src, dst, fbo;
    GLint u_size;
    unsigned gw, gh; /* the sample grid's size */
    uint8_t *samples;
    uint64_t modifiers[NFORMATS][MAX_MODIFIERS];
    int nmodifiers[NFORMATS]; /* -1: not importable; -2: no explicit modifier */
    int implicit;             /* -i: offer the implicit modifier alone */
} egl;

/* One PipeWire buffer's EGL image, made at its first frame. */
struct imported {
    EGLImageKHR image;
};

static struct {
    GDBusConnection *bus;
    char *sender; /* the unique name as a request path part */
    unsigned tokens;
    char *session;
    uint32_t node;

    struct pw_main_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct spa_hook core_listener;
    struct pw_stream *stream;
    struct spa_hook stream_listener;

    int memory_only;
    const struct format *format;
    struct spa_video_info_raw info;
    int dmabuf; /* the format has a modifier */

    unsigned long limit, frames, advancing, types[5];
    unsigned long negotiations; /* formats the stream was given */
    int have_last;
    uint16_t last;
    struct timespec first_at, last_at; /* CLOCK_MONOTONIC at those frames */
    int failed;                        /* the stream or the portal failed */
} c;

/** Return the name of a spa_data type, as PipeWire spells it. */
static const char *type_name(uint32_t type)
{
    switch (type) {
    case SPA_DATA_MemPtr:
        return "MemPtr";
    case SPA_DATA_MemFd:
        return "MemFd";
    case SPA_DATA_DmaBuf:
        return "DmaBuf";
    case SPA_DATA_MemId:
        return "MemId";
    default:
        return "Invalid";
    }
}

/** Print a diagnostic made of @fmt and @detail and exit with status 1. */
static void die(const char *fmt, const char *detail)
{
    fprintf(stderr, "consumer: ");
    fprintf(stderr, fmt, detail);
    fputc('\n', stderr);
    exit(1);
}

/* EGL and OpenGL ES */

static const char vertex_src[] = "attribute vec2 pos;\n"
                                 "void main() {\n"
                                 "    gl_Position = vec4(pos, 0.0, 1.0);\n"
                                 "}\n";

/* Each fragment of the grid samples one source pixel exactly. */
static const char fragment_src[] = "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                                   "precision highp float;\n"
                                   "#else\n"
                                   "precision mediump float;\n"
                                   "#endif\n"
                                   "uniform sampler2D tex;\n"
                                   "uniform vec2 size;\n"
                                   "void main() {\n"
                                   "    vec2 c = floor(gl_FragCoord.xy) * 8.0 + 4.5;\n"
                                   "    gl_FragColor = texture2D(tex, c / size);\n"
                                   "}\n";

/** Compile a shader of @kind from @src; return it, or 0 when it fails. */
static GLuint shader(GLenum kind, const char *src)
{
    GLuint s = glCreateShader(kind);
    GLint ok = 0;

    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    return ok ? s : 0;
}

/** Return 1 when the space-separated @list names the extension @name. */
static int has_ext(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *p = list;

    while (p && (p = strstr(p, name))) {
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0))
            return 1;
        p += n;
    }
    return 0;
}

/**
 * Open the render node @node, or the first that opens, and an OpenGL ES 2
 * context on it with no surface.
 *
 * Returns NULL on success, or why DMA-BUFs cannot be read there.
 */
static const char *egl_open(const char *node)
{
    static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    char path[64];
    const char *ext;
    int i;

    egl.fd = node ? open(node, O_RDWR | O_CLOEXEC) : -1;
    for (i = 128; !node && i < 192 && egl.fd < 0; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        egl.fd = open(path, O_RDWR | O_CLOEXEC);
    }
    if (egl.fd < 0)
        return "no render node opens";
    egl.gbm = gbm_create_device(egl.fd);
    if (!egl.gbm)
        return "gbm_create_device failed";
    egl.dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, egl.gbm, NULL);
    if (egl.dpy == EGL_NO_DISPLAY || !eglInitialize(egl.dpy, NULL, NULL))
        return "eglInitialize failed";
    ext = eglQueryString(egl.dpy, EGL_EXTENSIONS);
    if (!has_ext(ext, "EGL_EXT_image_dma_buf_import"))
        return "no EGL_EXT_image_dma_buf_import";
    if (!has_ext(ext, "EGL_EXT_image_dma_buf_import_modifiers"))
        return "no EGL_EXT_image_dma_buf_import_modifiers";
    if (!has_ext(ext, "EGL_KHR_surfaceless_context") || !has_ext(ext, "EGL_KHR_no_config_context"))
        return "no surfaceless or configless context";
    egl.query_formats =
        (PFNEGLQUERYDMABUFFORMATSEXTPROC)eglGetProcAddress("eglQueryDmaBufFormatsEXT");
    egl.query_modifiers =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    egl.create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    egl.destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    egl.image_target =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!egl.query_formats || !egl.query_modifiers || !egl.create_image || !egl.destroy_image ||
        !egl.image_target)
        return "an EGL entry point is missing";
    if (!eglBindAPI(EGL_OPENGL_ES_API))
        return "eglBindAPI failed";
    egl.ctx = eglCreateContext(egl.dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    if (egl.ctx == EGL_NO_CONTEXT ||
        !eglMakeCurrent(egl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl.ctx))
        return "no OpenGL ES 2 context";
    return NULL;
}

/**
 * Read the modifiers EGL imports for each offered format into egl.modifiers,
 * the implicit modifier last; a format EGL does not import gets -1.
 *
 * Returns NULL on success, or why the formats could not be read.
 */
static const char *egl_modifiers(void)
{
    EGLint fourccs[256], n = 0, i;
    unsigned f;

    if (!egl.query_formats(egl.dpy, 256, fourccs, &n))
        return "eglQueryDmaBufFormatsEXT failed";
    for (f = 0; f < NFORMATS; f++) {
        EGLuint64KHR mods[MAX_MODIFIERS];
        EGLBoolean external[MAX_MODIFIERS];
        EGLint m = 0, j;

        egl.nmodifiers[f] = -1;
        for (i = 0; i < n && (uint32_t)fourccs[i] != formats[f].drm; i++)
            ;
        if (i == n)
            continue;
        if (!egl.query_modifiers(egl.dpy, (EGLint)formats[f].drm, MAX_MODIFIERS - 1, mods, external,
                                 &m))
            m = 0;
        egl.nmodifiers[f] = 0;
        /* An external-only modifier cannot back a GL_TEXTURE_2D. */
        for (j = 0; j < m; j++)
            if (!external[j])
                egl.modifiers[f][egl.nmodifiers[f]++] = mods[j];
        /*
         * A driver that lists no modifier gets no DMA-BUF offer, unless -i
         * asks for the implicit modifier alone: Debian's portal-wlr 0.7.1
         * cannot allocate one for it (dev-log/88-desktops/upstream.md).
         */
        if (egl.nmodifiers[f] == 0 && !egl.implicit) {
            egl.nmodifiers[f] = -2;
            continue;
        }
        egl.modifiers[f][egl.nmodifiers[f]++] = MOD_INVALID;
    }
    return NULL;
}

/**
 * Make the program that samples a frame onto the grid, and its textures and
 * framebuffer.
 *
 * Returns NULL on success, or why the program could not be made.
 */
static const char *egl_program(void)
{
    static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    GLuint vs, fs;
    GLint ok = 0;

    vs = shader(GL_VERTEX_SHADER, vertex_src);
    fs = shader(GL_FRAGMENT_SHADER, fragment_src);
    if (!vs || !fs)
        return "the sampling shader did not compile";
    egl.program = glCreateProgram();
    glAttachShader(egl.program, vs);
    glAttachShader(egl.program, fs);
    glBindAttribLocation(egl.program, 0, "pos");
    glLinkProgram(egl.program);
    glGetProgramiv(egl.program, GL_LINK_STATUS, &ok);
    if (!ok)
        return "the sampling shader did not link";
    glUseProgram(egl.program);
    glUniform1i(glGetUniformLocation(egl.program, "tex"), 0);
    egl.u_size = glGetUniformLocation(egl.program, "size");
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    glGenTextures(1, &egl.src);
    glGenTextures(1, &egl.dst);
    glGenFramebuffers(1, &egl.fbo);
    return NULL;
}

/**
 * Make EGL ready to read DMA-BUFs on the render node @node.
 *
 * Returns NULL on success, or why DMA-BUFs cannot be read there.
 */
static const char *egl_init(const char *node)
{
    const char *why = egl_open(node);

    if (!why)
        why = egl_modifiers();
    if (!why)
        why = egl_program();
    return why;
}

/** Make the grid's framebuffer for a frame of @w by @h, when it changed. */
static void egl_grid(unsigned w, unsigned h)
{
    unsigned gw = w / PATTERN_STRIDE, gh = h / PATTERN_STRIDE;

    if (gw == egl.gw && gh == egl.gh)
        return;
    egl.gw = gw;
    egl.gh = gh;
    free(egl.samples);
    egl.samples = malloc((size_t)gw * gh * 4);
    if (!egl.samples)
        die("%s", "out of memory");
    glBindTexture(GL_TEXTURE_2D, egl.dst);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)gw, (GLsizei)gh, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, egl.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, egl.dst, 0);
}

/**
 * Read a DMA-BUF frame's samples into egl.samples, importing the buffer as
 * an EGL image at its first frame.
 *
 * Returns 0, or -1 when the buffer cannot be imported or sampled.
 */
static int egl_read(struct pw_buffer *b)
{
    struct spa_data *d = &b->buffer->datas[0];
    struct imported *im = b->user_data;
    unsigned w = c.info.size.width, h = c.info.size.height;

    if (!im) {
        EGLint attr[20];
        int k = 0;

        attr[k++] = EGL_WIDTH;
        attr[k++] = (EGLint)w;
        attr[k++] = EGL_HEIGHT;
        attr[k++] = (EGLint)h;
        attr[k++] = EGL_LINUX_DRM_FOURCC_EXT;
        attr[k++] = (EGLint)c.format->drm;
        attr[k++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attr[k++] = (EGLint)d->fd;
        attr[k++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attr[k++] = (EGLint)d->chunk->offset;
        attr[k++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attr[k++] = (EGLint)d->chunk->stride;
        if (c.info.modifier != MOD_INVALID) {
            attr[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attr[k++] = (EGLint)(c.info.modifier & 0xffffffffu);
            attr[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attr[k++] = (EGLint)(c.info.modifier >> 32);
        }
        attr[k] = EGL_NONE;
        im = calloc(1, sizeof(*im));
        if (!im)
            die("%s", "out of memory");
        im->image = egl.create_image(egl.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attr);
        b->user_data = im;
        if (im->image == EGL_NO_IMAGE_KHR)
            fprintf(stderr, "consumer: egl: import failed: 0x%x\n", (unsigned)eglGetError());
    }
    if (im->image == EGL_NO_IMAGE_KHR)
        return -1;
    egl_grid(w, h);
    glBindTexture(GL_TEXTURE_2D, egl.src);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    egl.image_target(GL_TEXTURE_2D, (GLeglImageOES)im->image);
    glBindFramebuffer(GL_FRAMEBUFFER, egl.fbo);
    glViewport(0, 0, (GLsizei)egl.gw, (GLsizei)egl.gh);
    glUniform2f(egl.u_size, (float)w, (float)h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(0, 0, (GLsizei)egl.gw, (GLsizei)egl.gh, GL_RGBA, GL_UNSIGNED_BYTE, egl.samples);
    return glGetError() == GL_NO_ERROR ? 0 : -1;
}

/* The portal */

struct response {
    int done;
    guint32 code;
    GVariant *results;
};

/**
 * Keep a Request's Response: its code and its results, which the waiter owns.
 */
static void on_response(GDBusConnection *bus, const gchar *sender, const gchar *path,
                        const gchar *iface, const gchar *signal, GVariant *params, gpointer data)
{
    struct response *r = data;

    (void)bus;
    (void)sender;
    (void)path;
    (void)iface;
    (void)signal;
    g_variant_get(params, "(u@a{sv})", &r->code, &r->results);
    r->done = 1;
}

/**
 * Call a ScreenCast method that answers through a Request, and wait for the
 * Request's Response.
 *
 * @session is the session handle or NULL, @middle a string argument after it
 * or NULL, and @opts the options, to which the handle token is added; the
 * builder is consumed. Returns the Response's results; exits when the call
 * fails or the Response's code is not 0.
 */
static GVariant *request(const char *method, const char *session, const char *middle,
                         GVariantBuilder *opts)
{
    struct response r = {0, 0, NULL};
    char token[32], *path;
    GVariant *params, *ret;
    GError *err = NULL;
    guint sub;

    snprintf(token, sizeof(token), "rach2_%u", ++c.tokens);
    path = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, c.sender, token);
    sub = g_dbus_connection_signal_subscribe(c.bus, NULL, "org.freedesktop.portal.Request",
                                             "Response", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                             on_response, &r, NULL);
    g_variant_builder_add(opts, "{sv}", "handle_token", g_variant_new_string(token));
    if (session && middle)
        params = g_variant_new("(osa{sv})", session, middle, opts);
    else if (session)
        params = g_variant_new("(oa{sv})", session, opts);
    else
        params = g_variant_new("(a{sv})", opts);
    ret =
        g_dbus_connection_call_sync(c.bus, PORTAL, PORTAL_PATH, SCREENCAST, method, params,
                                    G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!ret)
        die("portal: %s", err->message);
    g_variant_unref(ret);
    while (!r.done)
        g_main_context_iteration(NULL, TRUE);
    g_dbus_connection_signal_unsubscribe(c.bus, sub);
    g_free(path);
    if (r.code != 0) {
        fprintf(stderr, "consumer: portal: %s answered %u\n", method, (unsigned)r.code);
        exit(1);
    }
    return r.results;
}

/** Open the ScreenCast session and return the PipeWire connection's fd. */
static int portal_open(void)
{
    GVariantBuilder opts;
    GVariant *v, *results, *streams, *props;
    GUnixFDList *fds = NULL;
    GError *err = NULL;
    const char *name;
    gint32 index, w = 0, h = 0;
    char *p;
    int fd;

    c.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!c.bus)
        die("portal: %s", err->message);
    name = g_dbus_connection_get_unique_name(c.bus);
    c.sender = g_strdup(name + 1);
    for (p = c.sender; *p; p++)
        if (*p == '.')
            *p = '_';

    v = g_dbus_connection_call_sync(c.bus, PORTAL, PORTAL_PATH, "org.freedesktop.DBus.Properties",
                                    "Get", g_variant_new("(ss)", SCREENCAST, "version"),
                                    G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!v)
        die("portal: no ScreenCast: %s", err->message);
    {
        GVariant *inner;
        g_variant_get(v, "(v)", &inner);
        printf("consumer: portal: ScreenCast version %u\n", (unsigned)g_variant_get_uint32(inner));
        g_variant_unref(inner);
    }
    g_variant_unref(v);

    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "session_handle_token",
                          g_variant_new_string("rach2_session"));
    results = request("CreateSession", NULL, NULL, &opts);
    v = g_variant_lookup_value(results, "session_handle", NULL);
    if (!v)
        die("portal: %s", "CreateSession gave no session_handle");
    c.session = g_variant_dup_string(v, NULL);
    g_variant_unref(v);
    g_variant_unref(results);

    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "types", g_variant_new_uint32(1));
    g_variant_builder_add(&opts, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_unref(request("SelectSources", c.session, NULL, &opts));

    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    results = request("Start", c.session, "", &opts);
    streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams || g_variant_n_children(streams) < 1)
        die("portal: %s", "Start gave no stream");
    g_variant_get_child(streams, 0, "(u@a{sv})", &c.node, &props);
    g_variant_lookup(props, "size", "(ii)", &w, &h);
    printf("consumer: portal: stream node %u size %dx%d\n", (unsigned)c.node, (int)w, (int)h);
    g_variant_unref(props);
    g_variant_unref(streams);
    g_variant_unref(results);

    v = g_dbus_connection_call_with_unix_fd_list_sync(
        c.bus, PORTAL, PORTAL_PATH, SCREENCAST, "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", c.session, NULL), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
        -1, NULL, &fds, NULL, &err);
    if (!v)
        die("portal: OpenPipeWireRemote: %s", err->message);
    g_variant_get(v, "(h)", &index);
    fd = g_unix_fd_list_get(fds, index, &err);
    if (fd < 0)
        die("portal: %s", err->message);
    g_variant_unref(v);
    g_object_unref(fds);
    fflush(stdout);
    return fd;
}

/** Close the ScreenCast session, if one was opened. */
static void portal_close(void)
{
    GVariant *v;

    if (!c.session)
        return;
    v = g_dbus_connection_call_sync(c.bus, PORTAL, c.session, "org.freedesktop.portal.Session",
                                    "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    if (v)
        g_variant_unref(v);
}

/* The stream */

/**
 * Build the EnumFormat of formats[@f], as DMA-BUF with the modifiers EGL
 * gave when @with_modifiers is 1, and in memory when it is 0.
 */
static struct spa_pod *build_format(struct spa_pod_builder *b, unsigned f, int with_modifiers)
{
    struct spa_pod_frame obj, choice;
    struct spa_rectangle def = SPA_RECTANGLE(1280, 800);
    struct spa_rectangle min = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max = SPA_RECTANGLE(16384, 16384);
    struct spa_fraction rate = SPA_FRACTION(60, 1);
    struct spa_fraction rmin = SPA_FRACTION(0, 1);
    struct spa_fraction rmax = SPA_FRACTION(1000, 1);
    int i;

    spa_pod_builder_push_object(b, &obj, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format, SPA_POD_Id(formats[f].spa), 0);
    if (with_modifiers) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
                             SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &choice, SPA_CHOICE_Enum, 0);
        /* The first value of an enumeration is its default. */
        spa_pod_builder_long(b, (int64_t)egl.modifiers[f][0]);
        for (i = 0; i < egl.nmodifiers[f]; i++)
            spa_pod_builder_long(b, (int64_t)egl.modifiers[f][i]);
        spa_pod_builder_pop(b, &choice);
    }
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max),
                        SPA_FORMAT_VIDEO_framerate,
                        SPA_POD_CHOICE_RANGE_Fraction(&rate, &rmin, &rmax), 0);
    return spa_pod_builder_pop(b, &obj);
}

/**
 * Print the negotiated format and the buffers it asks for, unless they are
 * the last ones printed, and count the negotiation. @mod is the format's
 * modifier property, or NULL when it has none.
 */
static void format_line(const struct spa_pod_prop *mod)
{
    static char last[160];
    char line[160];
    int n;

    c.negotiations++;
    n = snprintf(line, sizeof(line), "consumer: format: %s %ux%u", c.format->name,
                 (unsigned)c.info.size.width, (unsigned)c.info.size.height);
    if (!mod) {
        c.info.modifier = MOD_INVALID;
        snprintf(line + n, sizeof(line) - n, " modifier none\nconsumer: buffers: memory\n");
    } else if (SPA_POD_TYPE(&mod->value) == SPA_TYPE_Choice &&
               SPA_POD_CHOICE_TYPE(&mod->value) != SPA_CHOICE_None) {
        snprintf(line + n, sizeof(line) - n,
                 " modifier 0x%016llx unfixed of %u\nconsumer: buffers: dmabuf\n",
                 (unsigned long long)c.info.modifier,
                 (unsigned)SPA_POD_CHOICE_N_VALUES(&mod->value));
    } else {
        snprintf(line + n, sizeof(line) - n, " modifier 0x%016llx\nconsumer: buffers: dmabuf\n",
                 (unsigned long long)c.info.modifier);
    }
    if (strcmp(line, last) != 0) {
        fputs(line, stdout);
        fflush(stdout);
        strcpy(last, line);
    }
}

/**
 * Record the negotiated format and ask for the buffer types it allows:
 * DMA-BUF when the format has a modifier, memory otherwise.
 */
static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2];
    const struct spa_pod_prop *mod;
    uint32_t media, sub;
    unsigned f;
    int types;

    (void)data;
    if (id != SPA_PARAM_Format || !param)
        return;
    if (spa_format_parse(param, &media, &sub) < 0 || media != SPA_MEDIA_TYPE_video ||
        sub != SPA_MEDIA_SUBTYPE_raw)
        return;
    memset(&c.info, 0, sizeof(c.info));
    spa_format_video_raw_parse(param, &c.info);
    c.format = NULL;
    for (f = 0; f < NFORMATS; f++)
        if (formats[f].spa == c.info.format)
            c.format = &formats[f];
    if (!c.format) {
        fprintf(stderr, "consumer: format: %u was not offered\n", (unsigned)c.info.format);
        c.failed = 1;
        pw_main_loop_quit(c.loop);
        return;
    }
    mod = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    c.dmabuf = mod != NULL;
    format_line(mod);
    types = c.dmabuf ? 1 << SPA_DATA_DmaBuf : 1 << SPA_DATA_MemFd | 1 << SPA_DATA_MemPtr;
    params[0] =
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                                   SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(types));
    params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                                           SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                                           SPA_PARAM_META_size,
                                           SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(c.stream, params, 2);
}

/** Destroy the EGL image of a buffer that leaves the stream. */
static void on_remove_buffer(void *data, struct pw_buffer *b)
{
    struct imported *im = b->user_data;

    (void)data;
    if (!im)
        return;
    if (im->image != EGL_NO_IMAGE_KHR)
        egl.destroy_image(egl.dpy, im->image);
    free(im);
    b->user_data = NULL;
}

/**
 * Give the first sample of a memory frame for pattern_read, with its row
 * stride in @stride, or NULL with the reason in @why when the frame's
 * buffer does not hold every byte pattern_read reads: a buffer of other
 * than one plane, a negative stride or one shorter than a row, a chunk
 * outside the mapped data, or a frame larger than its chunk.
 */
static const uint8_t *memory_samples(const struct spa_buffer *buf, unsigned *stride,
                                     const char **why)
{
    const struct spa_data *d = &buf->datas[0];
    const struct spa_chunk *k = d->chunk;
    unsigned w = c.info.size.width / PATTERN_STRIDE, h = c.info.size.height / PATTERN_STRIDE;
    uint64_t row = (uint64_t)c.info.size.width * 4, s, first, last;

    if (buf->n_datas != 1) {
        *why = "not one plane";
        return NULL;
    }
    if (k->stride < 0) {
        *why = "a negative stride";
        return NULL;
    }
    s = k->stride ? (uint64_t)k->stride : row;
    if (s < row) {
        *why = "a stride shorter than a row";
        return NULL;
    }
    if (k->offset > d->maxsize || k->size > d->maxsize - k->offset) {
        *why = "a chunk outside the buffer";
        return NULL;
    }
    first = s * (PATTERN_STRIDE / 2) + 4 * (PATTERN_STRIDE / 2) + (uint64_t)c.format->skip;
    /* pattern_read reads samples 0 to w - 1 of rows 0 to h - 1, three bytes
     * each, and none when w is not past PATTERN_NEIGHBOUR. */
    if (w > PATTERN_NEIGHBOUR && h > 0) {
        last = first + (uint64_t)(h - 1) * PATTERN_STRIDE * s +
               (uint64_t)(w - 1) * PATTERN_STRIDE * 4 + 2;
        if (last >= k->size) {
            *why = "a frame larger than its chunk";
            return NULL;
        }
    }
    *stride = (unsigned)s;
    return (const uint8_t *)d->data + k->offset + first;
}

/** Read one frame: its type, its step, and whether the step advanced. */
static void frame(struct pw_buffer *b)
{
    struct spa_data *d;
    struct spa_meta_header *h;
    struct pattern_reading r;
    int read = -1;

    if (b->buffer->n_datas == 0)
        return;
    d = &b->buffer->datas[0];
    h = spa_buffer_find_meta_data(b->buffer, SPA_META_Header, sizeof(*h));
    if ((h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED)) ||
        (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
        printf("consumer: buffer: corrupted, %s\n", type_name(d->type));
        return;
    }
    if (d->type != SPA_DATA_DmaBuf && d->chunk->size == 0)
        return;
    memset(&r, 0, sizeof(r));
    if (d->type == SPA_DATA_DmaBuf) {
        if (egl.dpy && egl_read(b) == 0) {
            pattern_read(egl.samples, egl.gw, egl.gh, 4, egl.gw * 4, 0, &r);
            read = 0;
        }
    } else if (d->data && c.format) {
        unsigned stride = 0;
        const char *why = NULL;
        const uint8_t *p = memory_samples(b->buffer, &stride, &why);

        if (p) {
            pattern_read(p, c.info.size.width / PATTERN_STRIDE, c.info.size.height / PATTERN_STRIDE,
                         4 * PATTERN_STRIDE, stride * PATTERN_STRIDE, c.format->blue_first, &r);
            read = 0;
        } else {
            printf("consumer: buffer: unread, %s: %s\n", type_name(d->type), why);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &c.last_at);
    if (c.frames++ == 0)
        c.first_at = c.last_at;
    if (d->type < 5)
        c.types[d->type]++;
    if (read == 0 && r.found) {
        if (!c.have_last || (uint16_t)(r.step - c.last) - 1u < 0x7fffu)
            c.advancing++;
        c.last = r.step;
        c.have_last = 1;
        printf("consumer: frame %lu: type %s, step %u, votes %u, others %u\n", c.frames,
               type_name(d->type), (unsigned)r.step, r.votes, r.others);
    } else {
        printf("consumer: frame %lu: type %s, step none, votes %u, others %u"
               "\n",
               c.frames, type_name(d->type), r.votes, r.others);
    }
    fflush(stdout);
}

/**
 * Read every buffer the stream has delivered, and stop after the last frame.
 */
static void on_process(void *data)
{
    struct pw_buffer *b;

    (void)data;
    while (c.frames < c.limit && (b = pw_stream_dequeue_buffer(c.stream))) {
        frame(b);
        pw_stream_queue_buffer(c.stream, b);
    }
    if (c.frames >= c.limit)
        pw_main_loop_quit(c.loop);
}

/** Stop the loop, as a failure, when the stream fails or disconnects early. */
static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
                             const char *error)
{
    (void)data;
    /* The consumer's own disconnect, after the last frame, is no failure. */
    if (c.frames >= c.limit)
        return;
    if (state == PW_STREAM_STATE_ERROR ||
        (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED)) {
        fprintf(stderr, "consumer: stream: %s%s%s\n", pw_stream_state_as_string(state),
                error ? ": " : "", error ? error : "");
        c.failed = 1;
        pw_main_loop_quit(c.loop);
    }
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

/**
 * Print PipeWire's errors, and stop the loop, as a failure, on the core's.
 */
static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)data;
    (void)seq;
    fprintf(stderr, "consumer: pipewire: object %u: %s: %s\n", (unsigned)id, spa_strerror(res),
            message);
    if (id == PW_ID_CORE) {
        c.failed = 1;
        pw_main_loop_quit(c.loop);
    }
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

/** Stop the loop on SIGINT or SIGTERM, so that the result is printed. */
static void on_signal(void *data, int sig)
{
    (void)data;
    (void)sig;
    pw_main_loop_quit(c.loop);
}

/** Print the usage and exit with status 2. */
static void usage(void)
{
    fprintf(stderr, "usage: consumer [-i | -m] [-n FRAMES] [-r RENDER_NODE]\n");
    exit(2);
}

/**
 * Print the result line: the frames, their buffer types, the negotiations and
 * the seconds from the first frame to the last with the rate over them.
 * Returns 1 when every frame up to the limit arrived and advanced.
 */
static int result(void)
{
    int pass = !c.failed && c.frames >= c.limit && c.advancing == c.frames;
    double seconds = (double)(c.last_at.tv_sec - c.first_at.tv_sec) +
                     (double)(c.last_at.tv_nsec - c.first_at.tv_nsec) / 1e9;
    unsigned i;

    printf("consumer: result: %s: frames %lu, advancing %lu", pass ? "pass" : "fail", c.frames,
           c.advancing);
    for (i = 1; i < 5; i++)
        if (c.types[i])
            printf(", %s %lu", type_name(i), c.types[i]);
    printf(", negotiations %lu, seconds %.3f, rate %.2f\n", c.negotiations, seconds,
           seconds > 0 ? (double)(c.frames - 1) / seconds : 0.0);
    fflush(stdout);
    return pass;
}

int main(int argc, char **argv)
{
    static uint8_t buf[65536];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2 * NFORMATS];
    const char *node = NULL, *why = NULL;
    unsigned n = 0, f;
    int opt, fd, pass;

    c.limit = 60;
    while ((opt = getopt(argc, argv, "imn:r:")) != -1) {
        switch (opt) {
        case 'i':
            egl.implicit = 1;
            break;
        case 'm':
            c.memory_only = 1;
            break;
        case 'n':
            c.limit = strtoul(optarg, NULL, 10);
            if (c.limit == 0)
                usage();
            break;
        case 'r':
            node = optarg;
            break;
        default:
            usage();
        }
    }
    if (optind != argc || (egl.implicit && c.memory_only))
        usage();

    pw_init(&argc, &argv);
    if (!c.memory_only) {
        why = egl_init(node);
        if (why) {
            printf("consumer: egl: %s; offering memory alone\n", why);
            if (egl.dpy && egl.dpy != EGL_NO_DISPLAY)
                eglTerminate(egl.dpy);
            egl.dpy = NULL;
        }
    }
    for (f = 0; !c.memory_only && !why && f < NFORMATS; f++) {
        if (egl.nmodifiers[f] == -2)
            printf("consumer: offer: %s dmabuf none\n", formats[f].name);
        if (egl.nmodifiers[f] < 0)
            continue;
        params[n++] = build_format(&b, f, 1);
        printf("consumer: offer: %s dmabuf modifiers %d\n", formats[f].name, egl.nmodifiers[f]);
    }
    for (f = 0; f < NFORMATS; f++)
        params[n++] = build_format(&b, f, 0);
    printf("consumer: offer: memory\n");
    fflush(stdout);

    fd = portal_open();
    c.loop = pw_main_loop_new(NULL);
    pw_loop_add_signal(pw_main_loop_get_loop(c.loop), SIGINT, on_signal, NULL);
    pw_loop_add_signal(pw_main_loop_get_loop(c.loop), SIGTERM, on_signal, NULL);
    c.context = pw_context_new(pw_main_loop_get_loop(c.loop), NULL, 0);
    c.core = pw_context_connect_fd(c.context, fd, NULL, 0);
    if (!c.core)
        die("pipewire: cannot connect: %s", strerror(errno));
    pw_core_add_listener(c.core, &c.core_listener, &core_events, NULL);
    c.stream = pw_stream_new(c.core, "rach2-screencast",
                             pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                                               "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
    pw_stream_add_listener(c.stream, &c.stream_listener, &stream_events, NULL);
    if (pw_stream_connect(c.stream, PW_DIRECTION_INPUT, c.node,
                          PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, n) < 0)
        die("%s", "pipewire: cannot connect the stream");
    pw_main_loop_run(c.loop);

    pass = result();
    pw_stream_disconnect(c.stream);
    pw_stream_destroy(c.stream);
    pw_core_disconnect(c.core);
    pw_context_destroy(c.context);
    pw_main_loop_destroy(c.loop);
    portal_close();
    return pass ? 0 : 1;
}
