/*
 * tilecheck.c: draw a pattern into tiled targets on a GPU and read it back
 * every way a driver can, so that a wrong swizzle or detiling shows as the
 * pixels and channels it moved.
 *
 *   tilecheck [-s] [NODE]
 *
 * NODE is a DRM render node, /dev/dri/renderD128 unless given. The program
 * makes an OpenGL 4.3 core context there through EGL's device platform; with
 * -s it takes Mesa's software renderer on the surfaceless platform instead,
 * to try the program on a machine without the GPU.
 *
 * Every pixel (x, y) of every target gets the four bytes h(x, y, c), c = 0
 * to 3 for red, green, blue and alpha, h being a 32-bit integer hash of x, y
 * and c cut to 8 bits, so that pixels moved by a wrong layout read back
 * different values, as do channels swapped or lost. A float target holds
 * h / 255. A check compares what it read with that and prints
 *
 *   tilecheck: NAME: ok
 *   tilecheck: NAME: wrong: R N, G N, B N, A N of P pixels; rows y%4 N N N N;
 *              first at X,Y: got (R, G, B, A), want (R, G, B, A)
 *
 * (on one line), counting a channel wrong when it is further from the
 * pattern than its format's step, and counting the rows that hold a wrong
 * pixel by y modulo 4, which is how a wrong bit-6 swizzle of an X tile
 * shows. A check that cannot run prints `tilecheck: NAME: skipped: WHY`.
 *
 * On an i915 node it first asks the kernel for the swizzle it reports for
 * X and Y tiles, as Mesa does (GEM_SET_TILING and GEM_GET_TILING), and for
 * each tiling makes a buffer of 1024 by 512 pixels with that tiling,
 * imports it into EGL as a dma-buf, and draws the pattern into it. Then:
 *
 *   kernel T raw     the buffer's bytes through a CPU map (GEM_MMAP), each
 *                    looked for where tiling T and each swizzle would put it;
 *                    the line names the swizzle and row order they match,
 *                    which is ok when it is the kernel's
 *   kernel T gtt     the buffer read in rows through a GTT map, which a
 *                    fence detiles
 *   kernel T read    glReadPixels from the buffer, Mesa's own detiling
 *
 * Then, for each of five formats, RGBA8, RGB10_A2, RGBA16F, R11F_G11F_B10F
 * and RGBA32F, it draws into a texture of 1000 by 700 that the driver tiles
 * itself, and into a renderbuffer with 4 samples resolved into such a
 * texture, where the format has 4 samples:
 *
 *   F read           glReadPixels into memory, which crocus detiles on the
 *                    CPU with the kernel's swizzle
 *   F gpu            texelFetch in a compute shader into a buffer, which
 *                    never meets a CPU's detiling
 *   F upload         the pattern given by glTexSubImage2D, which crocus
 *                    tiles on the CPU, then read as `gpu` reads
 *   F msaa4 read, F msaa4 gpu
 *
 * A wrong `read` or `upload` beside a right `gpu` is a detiling fault; a
 * wrong `gpu` is a fault of the drawing itself. The last line is
 *
 *   tilecheck: result: N checks, N wrong, N skipped
 *
 * and the status is 0 when none is wrong, 1 when one is, and 2 when the
 * context or a check's setup fails, with the reason on stderr.
 *
 * It declares the EGL and OpenGL names it uses and loads libEGL.so.1 by
 * name, so that one binary built on any glibc system runs on another, the
 * installed system's nix-ld among them, with that system's drivers.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/* ------------------------------------------------------------------------
 * EGL
 */

typedef void *EGLDisplay;
typedef void *EGLContext;
typedef void *EGLDeviceEXT;
typedef void *EGLImageKHR;
typedef int EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void (*EGLproc)(void);

#define EGL_NONE                        0x3038
#define EGL_EXTENSIONS                  0x3055
#define EGL_HEIGHT                      0x3056
#define EGL_WIDTH                       0x3057
#define EGL_OPENGL_API                  0x30A2
#define EGL_CONTEXT_MAJOR_VERSION       0x3098
#define EGL_CONTEXT_MINOR_VERSION       0x30FB
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_CORE_BIT     0x0001
#define EGL_PLATFORM_DEVICE_EXT         0x313F
#define EGL_PLATFORM_SURFACELESS_MESA   0x31DD
#define EGL_DRM_RENDER_NODE_FILE_EXT    0x3377
#define EGL_LINUX_DMA_BUF_EXT           0x3270
#define EGL_LINUX_DRM_FOURCC_EXT        0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT       0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT   0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT    0x3274
#define DRM_FORMAT_ABGR8888             0x34324241 /* 'AB24': R, G, B, A */

static struct {
    EGLproc (*GetProcAddress)(const char *);
    EGLint (*GetError)(void);
    EGLDisplay (*GetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
    EGLBoolean (*Initialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*Terminate)(EGLDisplay);
    EGLBoolean (*BindAPI)(EGLenum);
    EGLContext (*CreateContext)(EGLDisplay, void *, EGLContext, const EGLint *);
    EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext);
    EGLBoolean (*MakeCurrent)(EGLDisplay, void *, void *, EGLContext);
    const char *(*QueryString)(EGLDisplay, EGLint);
    EGLBoolean (*QueryDevicesEXT)(EGLint, EGLDeviceEXT *, EGLint *);
    const char *(*QueryDeviceStringEXT)(EGLDeviceEXT, EGLint);
    EGLImageKHR (*CreateImageKHR)(EGLDisplay, EGLContext, EGLenum, void *, const EGLint *);
    EGLBoolean (*DestroyImageKHR)(EGLDisplay, EGLImageKHR);
} egl;

/* ------------------------------------------------------------------------
 * OpenGL
 */

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned int GLbitfield;
typedef unsigned char GLboolean;
typedef char GLchar;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define GL_NO_ERROR              0
#define GL_TRIANGLES             0x0004
#define GL_DITHER                0x0BD0
#define GL_PACK_ALIGNMENT        0x0D05
#define GL_UNPACK_ALIGNMENT      0x0CF5
#define GL_TEXTURE_2D            0x0DE1
#define GL_FLOAT                 0x1406
#define GL_RGBA                  0x1908
#define GL_RENDERER              0x1F01
#define GL_VERSION               0x1F02
#define GL_NEAREST               0x2600
#define GL_TEXTURE_MAG_FILTER    0x2800
#define GL_TEXTURE_MIN_FILTER    0x2801
#define GL_COLOR_BUFFER_BIT      0x4000
#define GL_RGBA8                 0x8058
#define GL_RGB10_A2              0x8059
#define GL_TEXTURE0              0x84C0
#define GL_RGBA32F               0x8814
#define GL_RGBA16F               0x881A
#define GL_R11F_G11F_B10F        0x8C3A
#define GL_READ_FRAMEBUFFER      0x8CA8
#define GL_DRAW_FRAMEBUFFER      0x8CA9
#define GL_FRAMEBUFFER_COMPLETE  0x8CD5
#define GL_COLOR_ATTACHMENT0     0x8CE0
#define GL_FRAMEBUFFER           0x8D40
#define GL_RENDERBUFFER          0x8D41
#define GL_SAMPLES               0x80A9
#define GL_FRAGMENT_SHADER       0x8B30
#define GL_VERTEX_SHADER         0x8B31
#define GL_COMPUTE_SHADER        0x91B9
#define GL_COMPILE_STATUS        0x8B81
#define GL_LINK_STATUS           0x8B82
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_STATIC_READ           0x88E5
#define GL_MAP_READ_BIT          0x0001
#define GL_ALL_BARRIER_BITS      0xFFFFFFFFu
#define GL_NUM_SAMPLE_COUNTS     0x9380

static struct {
    GLenum (*GetError)(void);
    const unsigned char *(*GetString)(GLenum);
    void (*Disable)(GLenum);
    void (*PixelStorei)(GLenum, GLint);
    void (*Finish)(void);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    void (*GenTextures)(GLsizei, GLuint *);
    void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*BindTexture)(GLenum, GLuint);
    void (*ActiveTexture)(GLenum);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*TexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,
                          const void *);
    void (*EGLImageTargetTexture2DOES)(GLenum, void *);
    void (*GenFramebuffers)(GLsizei, GLuint *);
    void (*DeleteFramebuffers)(GLsizei, const GLuint *);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    void (*FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield,
                            GLenum);
    void (*GenRenderbuffers)(GLsizei, GLuint *);
    void (*DeleteRenderbuffers)(GLsizei, const GLuint *);
    void (*BindRenderbuffer)(GLenum, GLuint);
    void (*RenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void (*GetInternalformativ)(GLenum, GLenum, GLenum, GLsizei, GLint *);
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*CompileShader)(GLuint);
    void (*GetShaderiv)(GLuint, GLenum, GLint *);
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*DeleteShader)(GLuint);
    GLuint (*CreateProgram)(void);
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint *);
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*UseProgram)(GLuint);
    GLint (*GetUniformLocation)(GLuint, const GLchar *);
    void (*Uniform2i)(GLint, GLint, GLint);
    void (*GenVertexArrays)(GLsizei, GLuint *);
    void (*BindVertexArray)(GLuint);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*GenBuffers)(GLsizei, GLuint *);
    void (*DeleteBuffers)(GLsizei, const GLuint *);
    void (*BindBuffer)(GLenum, GLuint);
    void (*BindBufferBase)(GLenum, GLuint, GLuint);
    void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
    void *(*MapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
    GLboolean (*UnmapBuffer)(GLenum);
    void (*DispatchCompute)(GLuint, GLuint, GLuint);
    void (*MemoryBarrier)(GLbitfield);
} gl;

/* ------------------------------------------------------------------------
 * i915's interface (include/uapi/drm/i915_drm.h and drm.h)
 */

struct drm_version {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
};

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

struct drm_i915_gem_create {
    uint64_t size;
    uint32_t handle;
    uint32_t pad;
};

struct drm_i915_gem_mmap {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
    uint64_t size;
    uint64_t addr_ptr;
    uint64_t flags;
};

struct drm_i915_gem_set_domain {
    uint32_t handle;
    uint32_t read_domains;
    uint32_t write_domain;
};

struct drm_i915_gem_set_tiling {
    uint32_t handle;
    uint32_t tiling_mode;
    uint32_t stride;
    uint32_t swizzle_mode;
};

struct drm_i915_gem_get_tiling {
    uint32_t handle;
    uint32_t tiling_mode;
    uint32_t swizzle_mode;
    uint32_t phys_swizzle_mode;
};

struct drm_i915_gem_mmap_gtt {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

#define DRM_IOCTL_VERSION             _IOWR('d', 0x00, struct drm_version)
#define DRM_IOCTL_GEM_CLOSE           _IOW('d', 0x09, struct drm_gem_close)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD  _IOWR('d', 0x2d, struct drm_prime_handle)
#define DRM_IOCTL_I915_GEM_CREATE     _IOWR('d', 0x40 + 0x1b, struct drm_i915_gem_create)
#define DRM_IOCTL_I915_GEM_MMAP       _IOWR('d', 0x40 + 0x1e, struct drm_i915_gem_mmap)
#define DRM_IOCTL_I915_GEM_SET_DOMAIN _IOW('d', 0x40 + 0x1f, struct drm_i915_gem_set_domain)
#define DRM_IOCTL_I915_GEM_SET_TILING _IOWR('d', 0x40 + 0x21, struct drm_i915_gem_set_tiling)
#define DRM_IOCTL_I915_GEM_GET_TILING _IOWR('d', 0x40 + 0x22, struct drm_i915_gem_get_tiling)
#define DRM_IOCTL_I915_GEM_MMAP_GTT   _IOWR('d', 0x40 + 0x24, struct drm_i915_gem_mmap_gtt)

#define I915_TILING_NONE        0
#define I915_TILING_X           1
#define I915_TILING_Y           2
#define I915_BIT_6_SWIZZLE_NONE 0
#define I915_BIT_6_SWIZZLE_9    1
#define I915_BIT_6_SWIZZLE_9_10 2
#define I915_GEM_DOMAIN_CPU     0x01
#define I915_GEM_DOMAIN_GTT     0x40

/* ------------------------------------------------------------------------
 * The pattern and the checks
 */

/* The size of a buffer the kernel tiles, and of a texture the driver does. */
#define KW 1024
#define KH 512
#define TW 1000
#define TH 700

static int checks, wrong, skipped;

/** Print `tilecheck: WHAT` on stderr and exit with status 2. */
static void die(const char *what)
{
    fprintf(stderr, "tilecheck: %s\n", what);
    exit(2);
}

/** Return h(x, y, c), the pattern's byte for channel `c` of pixel (x, y): a
 * 32-bit integer hash (lowbias32) of the three, cut to 8 bits. */
static unsigned pattern(unsigned x, unsigned y, unsigned c)
{
    uint32_t v = x | y << 12 | c << 24;

    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    v ^= v >> 16;
    return v & 255u;
}

/* The same hash in GLSL, and the shader that draws the pattern. */
#define GLSL_PATTERN                                      \
    "uint pattern(uint x, uint y, uint c) {\n"            \
    "    uint v = x | (y << 12) | (c << 24);\n"           \
    "    v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15;\n" \
    "    v *= 0x846ca68bu; v ^= v >> 16;\n"               \
    "    return v & 255u;\n"                              \
    "}\n"

static const char *const draw_vs = "#version 430\n"
                                   "void main() {\n"
                                   "    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                                   "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                                   "}\n";

static const char *const draw_fs =
    "#version 430\n" GLSL_PATTERN "out vec4 color;\n"
    "void main() {\n"
    "    uvec2 p = uvec2(gl_FragCoord.xy);\n"
    "    color = vec4(pattern(p.x, p.y, 0u), pattern(p.x, p.y, 1u),\n"
    "                 pattern(p.x, p.y, 2u), pattern(p.x, p.y, 3u)) / 255.0;\n"
    "}\n";

static const char *const fetch_cs = "#version 430\n"
                                    "layout(local_size_x = 8, local_size_y = 8) in;\n"
                                    "layout(binding = 0) uniform sampler2D src;\n"
                                    "layout(std430, binding = 0) buffer Out { vec4 px[]; };\n"
                                    "uniform ivec2 size;\n"
                                    "void main() {\n"
                                    "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
                                    "    if (p.x < size.x && p.y < size.y)\n"
                                    "        px[p.y * size.x + p.x] = texelFetch(src, p, 0);\n"
                                    "}\n";

static GLuint draw_program, fetch_program, vao;

/**
 * A format under test: its name, its internal format, the largest error a
 * channel of it may show against the pattern's h / 255, and whether a
 * channel is stored at all (R11F_G11F_B10F has no alpha). An error is
 * absolute for a normalized format, a step of it and a little more, since
 * a GPU may convert a float to it by truncating, and relative to the value
 * for a float one, whose step grows with the value. A moved pixel is off
 * by far more.
 */
struct format {
    const char *name;
    GLenum internal;
    int is_float;
    double tol[4];
    int has[4];
};

static const struct format formats[] = {
    {"rgba8", GL_RGBA8, 0, {1.1 / 255, 1.1 / 255, 1.1 / 255, 1.1 / 255}, {1, 1, 1, 1}},
    {"rgb10a2", GL_RGB10_A2, 0, {1.1 / 1023, 1.1 / 1023, 1.1 / 1023, 0.6 / 3}, {1, 1, 1, 1}},
    {"rgba16f", GL_RGBA16F, 1, {1.0 / 1024, 1.0 / 1024, 1.0 / 1024, 1.0 / 1024}, {1, 1, 1, 1}},
    {"r11g11b10f", GL_R11F_G11F_B10F, 1, {1.0 / 64, 1.0 / 64, 1.0 / 32, 0}, {1, 1, 1, 0}},
    {"rgba32f", GL_RGBA32F, 1, {1e-6, 1e-6, 1e-6, 1e-6}, {1, 1, 1, 1}},
};

/** Return whether channel `c` of pixel (x, y) read as `got` matches the
 * pattern within format `f`'s step. */
static int channel_ok(const struct format *f, unsigned x, unsigned y, unsigned c, float got)
{
    double want = pattern(x, y, c) / 255.0;
    double tol = f->is_float ? f->tol[c] * (want > 1.0 / 255 ? want : 1.0 / 255) : f->tol[c];

    if (!f->has[c]) {
        return 1;
    }
    return fabs((double)got - want) <= tol && got == got;
}

/**
 * Judge `px`, the w by h pixels of a check read as four floats each, row
 * 0 first, against the pattern in format `f`, and print the check's line
 * under `name`.
 */
static void judge(const char *name, const struct format *f, const float *px, unsigned w, unsigned h)
{
    unsigned long bad[4] = {0, 0, 0, 0}, rows[4] = {0, 0, 0, 0};
    long first = -1;
    unsigned x, y, c;

    checks++;
    for (y = 0; y < h; y++) {
        int row_bad = 0;

        for (x = 0; x < w; x++) {
            const float *p = px + 4 * ((size_t)y * w + x);
            int pixel_bad = 0;

            for (c = 0; c < 4; c++) {
                if (!channel_ok(f, x, y, c, p[c])) {
                    bad[c]++;
                    pixel_bad = 1;
                }
            }
            if (pixel_bad) {
                row_bad = 1;
                if (first < 0) {
                    first = (long)y * w + x;
                }
            }
        }
        rows[y % 4] += row_bad;
    }
    if (first < 0) {
        printf("tilecheck: %s: ok\n", name);
        return;
    }
    wrong++;
    x = (unsigned)(first % w);
    y = (unsigned)(first / w);
    px += 4 * (size_t)first;
    printf("tilecheck: %s: wrong: R %lu, G %lu, B %lu, A %lu of %u pixels; rows y%%4 %lu %lu %lu "
           "%lu; first at %u,%u: got (%.1f, %.1f, %.1f, %.1f), want (%u, %u, %u, %u)\n",
           name, bad[0], bad[1], bad[2], bad[3], w * h, rows[0], rows[1], rows[2], rows[3], x, y,
           px[0] * 255.0, px[1] * 255.0, px[2] * 255.0, px[3] * 255.0, pattern(x, y, 0),
           pattern(x, y, 1), pattern(x, y, 2), pattern(x, y, 3));
}

/** Print that check `name` was skipped and why. */
static void skip(const char *name, const char *why)
{
    skipped++;
    printf("tilecheck: %s: skipped: %s\n", name, why);
}

/* ------------------------------------------------------------------------
 * EGL and GL setup
 */

/** Return the address of EGL or GL function `name`, or stop. */
static EGLproc need(const char *name)
{
    EGLproc p = egl.GetProcAddress(name);

    if (!p) {
        fprintf(stderr, "tilecheck: no %s\n", name);
        exit(2);
    }
    return p;
}

/* Store function `name` in `table.field`, whose type is its own; memcpy
 * moves the pointer between the two function types without an alias. */
#define NEED(table, field, name)                 \
    do {                                         \
        EGLproc p_ = need(name);                 \
        memcpy(&(table).field, &p_, sizeof(p_)); \
    } while (0)

/** Load libEGL.so.1 and the EGL and GL functions the checks use. */
static void load(void)
{
    void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL), *sym;

    if (!lib) {
        fprintf(stderr, "tilecheck: %s\n", dlerror());
        exit(2);
    }
    sym = dlsym(lib, "eglGetProcAddress");
    if (!sym) {
        die("no eglGetProcAddress in libEGL.so.1");
    }
    memcpy(&egl.GetProcAddress, &sym, sizeof(sym));
    NEED(egl, GetError, "eglGetError");
    NEED(egl, GetPlatformDisplayEXT, "eglGetPlatformDisplayEXT");
    NEED(egl, Initialize, "eglInitialize");
    NEED(egl, Terminate, "eglTerminate");
    NEED(egl, BindAPI, "eglBindAPI");
    NEED(egl, CreateContext, "eglCreateContext");
    NEED(egl, DestroyContext, "eglDestroyContext");
    NEED(egl, MakeCurrent, "eglMakeCurrent");
    NEED(egl, QueryString, "eglQueryString");
    NEED(egl, QueryDevicesEXT, "eglQueryDevicesEXT");
    NEED(egl, QueryDeviceStringEXT, "eglQueryDeviceStringEXT");
    NEED(egl, CreateImageKHR, "eglCreateImageKHR");
    NEED(egl, DestroyImageKHR, "eglDestroyImageKHR");

    NEED(gl, GetError, "glGetError");
    NEED(gl, GetString, "glGetString");
    NEED(gl, Disable, "glDisable");
    NEED(gl, PixelStorei, "glPixelStorei");
    NEED(gl, Finish, "glFinish");
    NEED(gl, Viewport, "glViewport");
    NEED(gl, ReadPixels, "glReadPixels");
    NEED(gl, GenTextures, "glGenTextures");
    NEED(gl, DeleteTextures, "glDeleteTextures");
    NEED(gl, BindTexture, "glBindTexture");
    NEED(gl, ActiveTexture, "glActiveTexture");
    NEED(gl, TexParameteri, "glTexParameteri");
    NEED(gl, TexStorage2D, "glTexStorage2D");
    NEED(gl, TexSubImage2D, "glTexSubImage2D");
    NEED(gl, EGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES");
    NEED(gl, GenFramebuffers, "glGenFramebuffers");
    NEED(gl, DeleteFramebuffers, "glDeleteFramebuffers");
    NEED(gl, BindFramebuffer, "glBindFramebuffer");
    NEED(gl, FramebufferTexture2D, "glFramebufferTexture2D");
    NEED(gl, FramebufferRenderbuffer, "glFramebufferRenderbuffer");
    NEED(gl, CheckFramebufferStatus, "glCheckFramebufferStatus");
    NEED(gl, BlitFramebuffer, "glBlitFramebuffer");
    NEED(gl, GenRenderbuffers, "glGenRenderbuffers");
    NEED(gl, DeleteRenderbuffers, "glDeleteRenderbuffers");
    NEED(gl, BindRenderbuffer, "glBindRenderbuffer");
    NEED(gl, RenderbufferStorageMultisample, "glRenderbufferStorageMultisample");
    NEED(gl, GetInternalformativ, "glGetInternalformativ");
    NEED(gl, CreateShader, "glCreateShader");
    NEED(gl, ShaderSource, "glShaderSource");
    NEED(gl, CompileShader, "glCompileShader");
    NEED(gl, GetShaderiv, "glGetShaderiv");
    NEED(gl, GetShaderInfoLog, "glGetShaderInfoLog");
    NEED(gl, DeleteShader, "glDeleteShader");
    NEED(gl, CreateProgram, "glCreateProgram");
    NEED(gl, AttachShader, "glAttachShader");
    NEED(gl, LinkProgram, "glLinkProgram");
    NEED(gl, GetProgramiv, "glGetProgramiv");
    NEED(gl, GetProgramInfoLog, "glGetProgramInfoLog");
    NEED(gl, UseProgram, "glUseProgram");
    NEED(gl, GetUniformLocation, "glGetUniformLocation");
    NEED(gl, Uniform2i, "glUniform2i");
    NEED(gl, GenVertexArrays, "glGenVertexArrays");
    NEED(gl, BindVertexArray, "glBindVertexArray");
    NEED(gl, DrawArrays, "glDrawArrays");
    NEED(gl, GenBuffers, "glGenBuffers");
    NEED(gl, DeleteBuffers, "glDeleteBuffers");
    NEED(gl, BindBuffer, "glBindBuffer");
    NEED(gl, BindBufferBase, "glBindBufferBase");
    NEED(gl, BufferData, "glBufferData");
    NEED(gl, MapBufferRange, "glMapBufferRange");
    NEED(gl, UnmapBuffer, "glUnmapBuffer");
    NEED(gl, DispatchCompute, "glDispatchCompute");
    NEED(gl, MemoryBarrier, "glMemoryBarrier");
}

/**
 * Make an OpenGL 4.3 core context current with no surface: on the EGL device
 * whose render node is `node`, or with `node` NULL on Mesa's software
 * renderer. Stops on a failure.
 */
static EGLDisplay context(const char *node)
{
    static const EGLint attribs[] = {EGL_CONTEXT_MAJOR_VERSION,
                                     4,
                                     EGL_CONTEXT_MINOR_VERSION,
                                     3,
                                     EGL_CONTEXT_OPENGL_PROFILE_MASK,
                                     EGL_CONTEXT_OPENGL_CORE_BIT,
                                     EGL_NONE};
    EGLDisplay d = NULL;
    EGLContext c;

    if (node) {
        EGLDeviceEXT devs[16];
        EGLint n = 0, i;

        if (!egl.QueryDevicesEXT(16, devs, &n)) {
            die("eglQueryDevicesEXT failed");
        }
        for (i = 0; i < n && !d; i++) {
            const char *f = egl.QueryDeviceStringEXT(devs[i], EGL_DRM_RENDER_NODE_FILE_EXT);

            if (f && strcmp(f, node) == 0) {
                d = egl.GetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT, devs[i], NULL);
            }
        }
        if (!d) {
            fprintf(stderr, "tilecheck: no EGL device has the render node %s\n", node);
            exit(2);
        }
    } else {
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        d = egl.GetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    }
    if (!d || !egl.Initialize(d, NULL, NULL)) {
        fprintf(stderr, "tilecheck: no EGL display: 0x%04x\n", (unsigned)egl.GetError());
        exit(2);
    }
    if (!egl.BindAPI(EGL_OPENGL_API)) {
        die("eglBindAPI(EGL_OPENGL_API) failed");
    }
    c = egl.CreateContext(d, NULL, NULL, attribs);
    if (!c || !egl.MakeCurrent(d, NULL, NULL, c)) {
        fprintf(stderr, "tilecheck: no OpenGL 4.3 core context: 0x%04x\n",
                (unsigned)egl.GetError());
        exit(2);
    }
    return d;
}

/** Compile shader `src` of `type` and return it, or stop with its log. */
static GLuint shader(GLenum type, const char *src)
{
    GLuint s = gl.CreateShader(type);
    GLint ok = 0;
    char log[2048];

    gl.ShaderSource(s, 1, &src, NULL);
    gl.CompileShader(s);
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        gl.GetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "tilecheck: shader: %s\n", log);
        exit(2);
    }
    return s;
}

/** Link the shaders `a` and, unless 0, `b` into a program, or stop. */
static GLuint program(GLuint a, GLuint b)
{
    GLuint p = gl.CreateProgram();
    GLint ok = 0;
    char log[2048];

    gl.AttachShader(p, a);
    if (b) {
        gl.AttachShader(p, b);
    }
    gl.LinkProgram(p);
    gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        gl.GetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "tilecheck: program: %s\n", log);
        exit(2);
    }
    gl.DeleteShader(a);
    if (b) {
        gl.DeleteShader(b);
    }
    return p;
}

/** Stop when GL has recorded an error, naming `where`. */
static void gl_check(const char *where)
{
    GLenum e = gl.GetError();

    if (e != GL_NO_ERROR) {
        fprintf(stderr, "tilecheck: %s: GL error 0x%04x\n", where, e);
        exit(2);
    }
}

/** Return a framebuffer whose colour is texture `tex`, or stop. */
static GLuint framebuffer_of(GLuint tex, const char *where)
{
    GLuint fb;

    gl.GenFramebuffers(1, &fb);
    gl.BindFramebuffer(GL_FRAMEBUFFER, fb);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "tilecheck: %s: framebuffer incomplete\n", where);
        exit(2);
    }
    return fb;
}

/** Draw the pattern into the bound framebuffer of w by h. */
static void draw(unsigned w, unsigned h)
{
    gl.Viewport(0, 0, (GLsizei)w, (GLsizei)h);
    gl.UseProgram(draw_program);
    gl.BindVertexArray(vao);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
}

/** Read framebuffer `fb` of w by h with glReadPixels as floats into `px`. */
static void read_pixels(GLuint fb, unsigned w, unsigned h, float *px)
{
    gl.BindFramebuffer(GL_FRAMEBUFFER, fb);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.ReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_FLOAT, px);
    gl_check("glReadPixels");
}

/** Read texture `tex` of w by h with texelFetch in a compute shader into a
 * shader storage buffer, and copy that into `px`. */
static void fetch(GLuint tex, unsigned w, unsigned h, float *px)
{
    size_t size = (size_t)w * h * 4 * sizeof(float);
    GLuint buf;
    void *map;

    gl.GenBuffers(1, &buf);
    gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
    gl.BufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)size, NULL, GL_STATIC_READ);
    gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.UseProgram(fetch_program);
    gl.Uniform2i(gl.GetUniformLocation(fetch_program, "size"), (GLint)w, (GLint)h);
    gl.DispatchCompute((w + 7) / 8, (h + 7) / 8, 1);
    gl.MemoryBarrier(GL_ALL_BARRIER_BITS);
    map = gl.MapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)size, GL_MAP_READ_BIT);
    if (!map) {
        die("glMapBufferRange of the fetch's buffer failed");
    }
    memcpy(px, map, size);
    gl.UnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    gl.DeleteBuffers(1, &buf);
    gl_check("fetch");
}

/** Return a w by h texture of format `internal` with nearest filtering. */
static GLuint texture(GLenum internal, unsigned w, unsigned h)
{
    GLuint tex;

    gl.GenTextures(1, &tex);
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.TexStorage2D(GL_TEXTURE_2D, 1, internal, (GLsizei)w, (GLsizei)h);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return tex;
}

/* ------------------------------------------------------------------------
 * The checks of buffers the kernel tiles
 */

static const char *const swizzle_names[] = {"none",    "9",    "9/10",   "9/11",
                                            "9/10/11", "9/17", "9/10/17"};

/** Return the name of swizzle mode `s`. */
static const char *swizzle_name(uint32_t s)
{
    return s < sizeof(swizzle_names) / sizeof(swizzle_names[0]) ? swizzle_names[s] : "unknown";
}

/**
 * Return where byte `v` of a linear surface of `stride` lies once tiled
 * with `tiling` and swizzled with `swizzle` (none, 9 or 9/10), as Linux's
 * selftest tiled_offset: X tiles of 8 rows of 512 bytes, Y tiles of 8
 * columns of 32 rows of 16 bytes.
 */
static uint32_t tiled_offset(uint32_t tiling, uint32_t stride, uint32_t swizzle, uint32_t v)
{
    uint32_t height = tiling == I915_TILING_Y ? 32u : 8u;
    uint32_t y = v / stride, x = v % stride, t;

    t = y / height;
    y %= height;
    v = t * stride * height;
    if (tiling == I915_TILING_X) {
        v += y * 512u + (x / 512u) * 4096u + x % 512u;
    } else {
        v += y * 16u + (x / 16u) * 512u + x % 16u;
    }
    if (swizzle == I915_BIT_6_SWIZZLE_9) {
        v ^= (v >> 3) & 64u;
    } else if (swizzle == I915_BIT_6_SWIZZLE_9_10) {
        v ^= ((v >> 3) ^ (v >> 4)) & 64u;
    }
    return v;
}

/**
 * Count the bytes of the KW by KH pattern that `raw`, a buffer tiled with
 * `tiling` at a stride of KW * 4, holds where `swizzle` puts them, with
 * the rows in the order drawn, or the other way up when `flip` is set.
 */
static unsigned long raw_matches(const unsigned char *raw, uint32_t tiling, uint32_t swizzle,
                                 int flip)
{
    unsigned long n = 0;
    unsigned x, y, c;

    for (y = 0; y < KH; y++) {
        unsigned row = flip ? KH - 1 - y : y;

        for (x = 0; x < KW; x++) {
            for (c = 0; c < 4; c++) {
                uint32_t v = row * KW * 4u + x * 4u + c;

                n += raw[tiled_offset(tiling, KW * 4u, swizzle, v)] == pattern(x, y, c);
            }
        }
    }
    return n;
}

/** Return the render node's kernel driver's name, "" when it has none. */
static const char *driver_name(int fd)
{
    static char name[64];
    struct drm_version v;

    memset(&v, 0, sizeof(v));
    v.name = name;
    v.name_len = sizeof(name) - 1;
    if (ioctl(fd, DRM_IOCTL_VERSION, &v) != 0) {
        return "";
    }
    name[v.name_len < sizeof(name) ? v.name_len : sizeof(name) - 1] = '\0';
    return name;
}

/** Make a GEM object of `size` with `tiling` at `stride` on `fd`; return its
 * handle and the swizzle GET_TILING reports in `*swizzle`, or stop. */
static uint32_t tiled_object(int fd, uint64_t size, uint32_t tiling, uint32_t stride,
                             uint32_t *swizzle)
{
    struct drm_i915_gem_create create;
    struct drm_i915_gem_set_tiling set;
    struct drm_i915_gem_get_tiling get;

    memset(&create, 0, sizeof(create));
    create.size = size;
    if (ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &create) != 0) {
        die("GEM_CREATE failed");
    }
    memset(&set, 0, sizeof(set));
    set.handle = create.handle;
    set.tiling_mode = tiling;
    set.stride = stride;
    if (ioctl(fd, DRM_IOCTL_I915_GEM_SET_TILING, &set) != 0) {
        die("GEM_SET_TILING failed");
    }
    memset(&get, 0, sizeof(get));
    get.handle = create.handle;
    if (ioctl(fd, DRM_IOCTL_I915_GEM_GET_TILING, &get) != 0 || get.tiling_mode != tiling) {
        die("GEM_GET_TILING failed");
    }
    if (get.swizzle_mode != set.swizzle_mode || get.phys_swizzle_mode != get.swizzle_mode) {
        printf("tilecheck: kernel %s: SET_TILING says swizzle %s, GET_TILING %s, physical %s\n",
               tiling == I915_TILING_X ? "X" : "Y", swizzle_name(set.swizzle_mode),
               swizzle_name(get.swizzle_mode), swizzle_name(get.phys_swizzle_mode));
    }
    *swizzle = get.swizzle_mode;
    return create.handle;
}

/** Map GEM object `handle` of `size` on `fd` for the CPU, through its pages
 * (`gtt` 0) or through the aperture and a fence (`gtt` 1), after moving it
 * to that domain, which waits for the GPU; stop on a failure. */
static void *map_object(int fd, uint32_t handle, uint64_t size, int gtt)
{
    struct drm_i915_gem_set_domain dom;
    void *p;

    if (gtt) {
        struct drm_i915_gem_mmap_gtt m;

        memset(&m, 0, sizeof(m));
        m.handle = handle;
        if (ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_GTT, &m) != 0) {
            die("GEM_MMAP_GTT failed");
        }
        p = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, (off_t)m.offset);
        if (p == MAP_FAILED) {
            die("mmap of the GTT offset failed");
        }
    } else {
        struct drm_i915_gem_mmap m;

        memset(&m, 0, sizeof(m));
        m.handle = handle;
        m.size = size;
        if (ioctl(fd, DRM_IOCTL_I915_GEM_MMAP, &m) != 0) {
            die("GEM_MMAP failed");
        }
        p = (void *)(uintptr_t)m.addr_ptr;
    }
    memset(&dom, 0, sizeof(dom));
    dom.handle = handle;
    dom.read_domains = gtt ? I915_GEM_DOMAIN_GTT : I915_GEM_DOMAIN_CPU;
    if (ioctl(fd, DRM_IOCTL_I915_GEM_SET_DOMAIN, &dom) != 0) {
        die("GEM_SET_DOMAIN failed");
    }
    return p;
}

/** Return GEM object `handle` on `fd`, KW by KH pixels at a stride of KW *
 * 4, as an EGL image of R, G, B and A bytes, or NULL when the driver does
 * not import it. */
static EGLImageKHR import_object(EGLDisplay d, int fd, uint32_t handle)
{
    struct drm_prime_handle prime;
    EGLint attribs[13];
    EGLImageKHR image;
    unsigned i = 0;

    memset(&prime, 0, sizeof(prime));
    prime.handle = handle;
    prime.flags = O_CLOEXEC | O_RDWR;
    if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) != 0) {
        die("PRIME_HANDLE_TO_FD failed");
    }
    attribs[i++] = EGL_WIDTH;
    attribs[i++] = KW;
    attribs[i++] = EGL_HEIGHT;
    attribs[i++] = KH;
    attribs[i++] = EGL_LINUX_DRM_FOURCC_EXT;
    attribs[i++] = DRM_FORMAT_ABGR8888;
    attribs[i++] = EGL_DMA_BUF_PLANE0_FD_EXT;
    attribs[i++] = prime.fd;
    attribs[i++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
    attribs[i++] = 0;
    attribs[i++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
    attribs[i++] = KW * 4;
    attribs[i] = EGL_NONE;
    image = egl.CreateImageKHR(d, NULL, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    close(prime.fd);
    if (!image) {
        fprintf(stderr, "tilecheck: eglCreateImageKHR: 0x%04x\n", (unsigned)egl.GetError());
    }
    return image;
}

/**
 * Look for the pattern, drawn by the GPU, in the raw pages of GEM object
 * `handle` of `size` on `fd`, tiled with `tiling` (named `t`), under each
 * swizzle and both row orders, and print the check's line: ok when every
 * byte is where the kernel's `swizzle` puts it. Return 1 when the rows
 * matched best upside down, else 0.
 */
static int raw_check(int fd, uint32_t handle, uint64_t size, uint32_t tiling, const char *t,
                     uint32_t swizzle)
{
    static const uint32_t modes[] = {I915_BIT_6_SWIZZLE_NONE, I915_BIT_6_SWIZZLE_9,
                                     I915_BIT_6_SWIZZLE_9_10};
    const unsigned long all = (unsigned long)KW * KH * 4;
    unsigned char *raw = map_object(fd, handle, size, 0);
    unsigned long best = 0;
    uint32_t best_mode = 0;
    int best_flip = 0, flip;
    unsigned i;

    for (flip = 0; flip < 2; flip++) {
        for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
            unsigned long n = raw_matches(raw, tiling, modes[i], flip);

            if (n > best) {
                best = n;
                best_mode = modes[i];
                best_flip = flip;
            }
        }
    }
    munmap(raw, size);
    checks++;
    if (best == all && best_mode == swizzle) {
        printf("tilecheck: kernel %s raw: ok: swizzle %s, rows %s\n", t, swizzle_name(best_mode),
               best_flip ? "upside down" : "as drawn");
    } else {
        wrong++;
        printf("tilecheck: kernel %s raw: wrong: best swizzle %s, rows %s, %lu of %lu bytes; "
               "the kernel reports %s\n",
               t, swizzle_name(best_mode), best_flip ? "upside down" : "as drawn", best, all,
               swizzle_name(swizzle));
    }
    return best_flip;
}

/**
 * Check a buffer that the kernel tiles with `tiling`: draw the pattern into
 * it through EGL's dma-buf import, then read it raw through the CPU, through
 * a GTT map and with glReadPixels, as the opening comment says.
 */
static void kernel_checks(EGLDisplay d, int fd, uint32_t tiling, float *px)
{
    const char *t = tiling == I915_TILING_X ? "X" : "Y";
    const uint64_t size = (uint64_t)KW * 4 * KH;
    char name[64];
    struct drm_gem_close close_arg;
    uint32_t handle, swizzle;
    int flip;
    unsigned x, y, c;
    EGLImageKHR image;
    GLuint tex, fb;
    unsigned char *gtt;

    handle = tiled_object(fd, size, tiling, KW * 4, &swizzle);
    printf("tilecheck: kernel %s: swizzle %s\n", t, swizzle_name(swizzle));
    image = import_object(d, fd, handle);
    if (!image) {
        snprintf(name, sizeof(name), "kernel %s", t);
        skip(name, "the driver did not import the buffer");
        return;
    }
    gl.GenTextures(1, &tex);
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.EGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    gl_check("glEGLImageTargetTexture2DOES");
    fb = framebuffer_of(tex, "kernel");
    draw(KW, KH);
    gl.Finish();
    gl_check("kernel draw");

    flip = raw_check(fd, handle, size, tiling, t, swizzle);

    /* The same through a fence, which detiles as the GPU tiled, rows as
     * the raw check found them. */
    gtt = map_object(fd, handle, size, 1);
    for (y = 0; y < KH; y++) {
        const unsigned char *row = gtt + (size_t)(flip ? KH - 1 - y : y) * KW * 4;

        for (x = 0; x < KW; x++) {
            for (c = 0; c < 4; c++) {
                px[4 * ((size_t)y * KW + x) + c] = row[4 * x + c] / 255.0f;
            }
        }
    }
    munmap(gtt, size);
    snprintf(name, sizeof(name), "kernel %s gtt", t);
    judge(name, &formats[0], px, KW, KH);

    read_pixels(fb, KW, KH, px);
    snprintf(name, sizeof(name), "kernel %s read", t);
    judge(name, &formats[0], px, KW, KH);

    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.DeleteFramebuffers(1, &fb);
    gl.DeleteTextures(1, &tex);
    egl.DestroyImageKHR(d, image);
    memset(&close_arg, 0, sizeof(close_arg));
    close_arg.handle = handle;
    (void)ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_arg);
}

/* ------------------------------------------------------------------------
 * The checks of textures the driver tiles
 */

/** Return whether `internal` takes renderbuffers of 4 samples. */
static int has_4_samples(GLenum internal)
{
    GLint n = 0, counts[16], i;

    gl.GetInternalformativ(GL_RENDERBUFFER, internal, GL_NUM_SAMPLE_COUNTS, 1, &n);
    if (n > 16) {
        n = 16;
    }
    gl.GetInternalformativ(GL_RENDERBUFFER, internal, GL_SAMPLES, n, counts);
    gl_check("glGetInternalformativ");
    for (i = 0; i < n; i++) {
        if (counts[i] == 4) {
            return 1;
        }
    }
    return 0;
}

/** Run the checks of format `f` on textures of TW by TH, as the opening
 * comment says, reading into `px`. */
static void format_checks(const struct format *f, float *px)
{
    char name[64];
    GLuint tex, fb, up, rb, msfb;
    unsigned x, y, c;

    /* Drawn into a texture. */
    tex = texture(f->internal, TW, TH);
    fb = framebuffer_of(tex, f->name);
    draw(TW, TH);
    gl_check(f->name);
    read_pixels(fb, TW, TH, px);
    snprintf(name, sizeof(name), "%s read", f->name);
    judge(name, f, px, TW, TH);
    fetch(tex, TW, TH, px);
    snprintf(name, sizeof(name), "%s gpu", f->name);
    judge(name, f, px, TW, TH);

    /* Given by the CPU. */
    for (y = 0; y < TH; y++) {
        for (x = 0; x < TW; x++) {
            for (c = 0; c < 4; c++) {
                px[4 * ((size_t)y * TW + x) + c] = pattern(x, y, c) / 255.0f;
            }
        }
    }
    up = texture(f->internal, TW, TH);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, TW, TH, GL_RGBA, GL_FLOAT, px);
    gl_check("glTexSubImage2D");
    memset(px, 0, (size_t)TW * TH * 4 * sizeof(float));
    fetch(up, TW, TH, px);
    snprintf(name, sizeof(name), "%s upload", f->name);
    judge(name, f, px, TW, TH);
    gl.DeleteTextures(1, &up);

    /* Drawn with 4 samples, resolved into the first texture. */
    snprintf(name, sizeof(name), "%s msaa4", f->name);
    if (!has_4_samples(f->internal)) {
        skip(name, "no renderbuffer of 4 samples in this format");
    } else {
        gl.GenRenderbuffers(1, &rb);
        gl.BindRenderbuffer(GL_RENDERBUFFER, rb);
        gl.RenderbufferStorageMultisample(GL_RENDERBUFFER, 4, f->internal, TW, TH);
        gl.GenFramebuffers(1, &msfb);
        gl.BindFramebuffer(GL_FRAMEBUFFER, msfb);
        gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
        if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            skip(name, "the framebuffer of 4 samples is incomplete");
        } else {
            draw(TW, TH);
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, msfb);
            gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
            gl.BlitFramebuffer(0, 0, TW, TH, 0, 0, TW, TH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            gl_check(name);
            read_pixels(fb, TW, TH, px);
            snprintf(name, sizeof(name), "%s msaa4 read", f->name);
            judge(name, f, px, TW, TH);
            fetch(tex, TW, TH, px);
            snprintf(name, sizeof(name), "%s msaa4 gpu", f->name);
            judge(name, f, px, TW, TH);
        }
        gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
        gl.DeleteFramebuffers(1, &msfb);
        gl.DeleteRenderbuffers(1, &rb);
    }
    gl.DeleteFramebuffers(1, &fb);
    gl.DeleteTextures(1, &tex);
}

int main(int argc, char **argv)
{
    const char *node = "/dev/dri/renderD128";
    int software = 0, fd = -1;
    EGLDisplay d;
    float *px;
    unsigned i;

    if (argc > 1 && strcmp(argv[1], "-s") == 0) {
        software = 1;
        argc--;
        argv++;
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fprintf(stderr, "usage: tilecheck [-s] [NODE]\n");
        return 2;
    }
    if (argc == 2) {
        node = argv[1];
    }
    px = malloc((size_t)KW * KH * 4 * sizeof(float) > (size_t)TW * TH * 4 * sizeof(float)
                    ? (size_t)KW * KH * 4 * sizeof(float)
                    : (size_t)TW * TH * 4 * sizeof(float));
    if (!px) {
        die("out of memory");
    }
    load();
    d = context(software ? NULL : node);
    printf("tilecheck: renderer: %s, %s\n", (const char *)gl.GetString(GL_RENDERER),
           (const char *)gl.GetString(GL_VERSION));
    gl.Disable(GL_DITHER);
    gl.GenVertexArrays(1, &vao);
    draw_program = program(shader(GL_VERTEX_SHADER, draw_vs), shader(GL_FRAGMENT_SHADER, draw_fs));
    fetch_program = program(shader(GL_COMPUTE_SHADER, fetch_cs), 0);

    if (software) {
        skip("kernel", "software renderer");
    } else {
        fd = open(node, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "tilecheck: %s: %s\n", node, strerror(errno));
            return 2;
        }
        if (strcmp(driver_name(fd), "i915") != 0) {
            skip("kernel", "the node's driver is not i915");
        } else {
            kernel_checks(d, fd, I915_TILING_X, px);
            kernel_checks(d, fd, I915_TILING_Y, px);
        }
    }
    for (i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        format_checks(&formats[i], px);
    }
    printf("tilecheck: result: %d checks, %d wrong, %d skipped\n", checks, wrong, skipped);
    free(px);
    if (fd >= 0) {
        close(fd);
    }
    egl.MakeCurrent(d, NULL, NULL, NULL);
    egl.Terminate(d);
    return wrong ? 1 : 0;
}
