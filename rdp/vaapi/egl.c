/* Use GLES to write NV12 planes owned by VA-API without a CPU pixel copy. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <va/va_drmcommon.h>

#include "egl.h"

struct rdp_egl {
    int fd;
    struct gbm_device *gbm;
    EGLDisplay display;
    EGLContext context;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
    GLuint program, framebuffer;
    GLint mode, plane, width;
};

struct binding {
    EGLDisplay display;
    EGLContext context;
    EGLSurface draw, read;
};

static const char vertex_text[] =
    "#version 300 es\n"
    "void main(){\n"
    " vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);\n"
    " gl_Position=vec4(p*2.0-1.0,0.0,1.0);\n"
    "}\n";

/* Modes: 0 main view, 1 AVC444 chroma, 2 AVC444v2 chroma. */
static const char fragment_text[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform sampler2D rgb;\n"
    "uniform int mode, plane, width;\n"
    "out vec4 value;\n"
    "vec3 sample_at(ivec2 p){\n"
    " vec3 c=texelFetch(rgb,min(p,textureSize(rgb,0)-1),0).rgb;\n"
    " return vec3(dot(c,vec3(47,157,16))+16.0,\n"
    "             dot(c,vec3(-26,-86,112))+128.0,\n"
    "             dot(c,vec3(112,-102,-10))+128.0)/255.0;\n"
    "}\n"
    "void main(){\n"
    " ivec2 p=ivec2(gl_FragCoord.xy);\n"
    " vec2 out_uv;\n"
    " float y;\n"
    " if(mode==3){\n"
    "  value=texelFetch(rgb,p,0);\n"
    "  return;\n"
    " }\n"
    " if(plane==0){\n"
    "  if(mode==0) y=sample_at(p).x;\n"
    "  else if(mode==1){\n"
    "   int row=(p.y/16)*16+(p.y%8)*2+1;\n"
    "   vec2 uv=sample_at(ivec2(p.x,row)).yz;\n"
    "   y=p.y%16<8 ? uv.x : uv.y;\n"
    "  } else {\n"
    "   vec2 uv=sample_at(ivec2(2*(p.x%(width/2))+1,p.y)).yz;\n"
    "   y=p.x<width/2 ? uv.x : uv.y;\n"
    "  }\n"
    "  value=vec4(y,0,0,1);\n"
    " } else {\n"
    "  ivec2 q=2*p;\n"
    "  if(mode==0) out_uv=(sample_at(q).yz+sample_at(q+ivec2(1,0)).yz+\n"
    "      sample_at(q+ivec2(0,1)).yz+sample_at(q+ivec2(1,1)).yz)*0.25;\n"
    "  else if(mode==1) out_uv=sample_at(q+ivec2(1,0)).yz;\n"
    "  else {\n"
    "   ivec2 left=ivec2(4*(p.x%(width/4)),q.y+1);\n"
    "   vec2 a=sample_at(left).yz, b=sample_at(left+ivec2(2,0)).yz;\n"
    "   out_uv=p.x<width/4 ? vec2(a.x,b.x) : vec2(a.y,b.y);\n"
    "  }\n"
    "  value=vec4(out_uv,0,1);\n"
    " }\n"
    "}\n";

/** Save the calling thread's EGL binding and make our context current. */
static int bind(struct rdp_egl *e, struct binding *prev)
{
    prev->display = eglGetCurrentDisplay();
    prev->context = eglGetCurrentContext();
    prev->draw = eglGetCurrentSurface(EGL_DRAW);
    prev->read = eglGetCurrentSurface(EGL_READ);
    return eglMakeCurrent(e->display, EGL_NO_SURFACE, EGL_NO_SURFACE, e->context);
}

/** Restore the calling thread's previous EGL binding. */
static void restore(struct rdp_egl *e, const struct binding *prev)
{
    if (prev->display == EGL_NO_DISPLAY)
        eglMakeCurrent(e->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    else
        eglMakeCurrent(prev->display, prev->draw, prev->read, prev->context);
}

/** Compile one shader and return zero on failure. */
static GLuint shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    GLint ok;

    if (!id)
        return 0;
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (ok)
        return id;
    glDeleteShader(id);
    return 0;
}

/** Build the program and allocate its framebuffer. The context is current. */
static int setup(struct rdp_egl *e)
{
    GLuint vertex = shader(GL_VERTEX_SHADER, vertex_text);
    GLuint fragment = shader(GL_FRAGMENT_SHADER, fragment_text);
    GLint ok = 0;

    if (vertex && fragment) {
        e->program = glCreateProgram();
        glAttachShader(e->program, vertex);
        glAttachShader(e->program, fragment);
        glLinkProgram(e->program);
        glGetProgramiv(e->program, GL_LINK_STATUS, &ok);
    }
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    if (!ok)
        return 0;
    glUseProgram(e->program);
    glUniform1i(glGetUniformLocation(e->program, "rgb"), 0);
    e->mode = glGetUniformLocation(e->program, "mode");
    e->plane = glGetUniformLocation(e->program, "plane");
    e->width = glGetUniformLocation(e->program, "width");
    glGenFramebuffers(1, &e->framebuffer);
    return e->framebuffer != 0;
}

/** Free the share group and the display's render node. */
void rdp_egl_close(struct rdp_egl *e)
{
    if (!e)
        return;
    if (e->context != EGL_NO_CONTEXT)
        eglDestroyContext(e->display, e->context);
    if (e->display != EGL_NO_DISPLAY)
        eglTerminate(e->display);
    if (e->gbm)
        gbm_device_destroy(e->gbm);
    if (e->fd >= 0)
        close(e->fd);
    free(e);
}

/** Make a surfaceless GLES 3 context on the same GPU as the encoder. */
struct rdp_egl *rdp_egl_open(const char *node)
{
    /* Mesa's GBM platform has no pbuffer config, and the context needs no surface. */
    static const EGLint config[] = {EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                    EGL_NONE};
    static const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    struct rdp_egl *e = calloc(1, sizeof(*e));
    struct binding prev;
    EGLConfig cfg;
    EGLint n;
    int ok;
    EGLenum api;

    if (!e)
        return NULL;
    api = eglQueryAPI();
    e->fd = open(node, O_RDWR | O_CLOEXEC);
    if (e->fd < 0 || !(e->gbm = gbm_create_device(e->fd)))
        goto fail;
    e->display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, e->gbm, NULL);
    if (e->display == EGL_NO_DISPLAY || !eglInitialize(e->display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API) || !eglChooseConfig(e->display, config, &cfg, 1, &n) || !n)
        goto fail;
    e->context = eglCreateContext(e->display, cfg, EGL_NO_CONTEXT, attrs);
    e->image_target =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (e->context == EGL_NO_CONTEXT || !e->image_target || !bind(e, &prev))
        goto fail;
    ok = setup(e);
    restore(e, &prev);
    eglBindAPI(api);
    if (ok)
        return e;
fail:
    eglBindAPI(api);
    rdp_egl_close(e);
    return NULL;
}

/** Import one plane as a texture. Both the EGL image and its GL name are ours. */
static GLuint texture(struct rdp_egl *e, int fd, unsigned offset, unsigned pitch,
                      uint64_t modifier, uint32_t format, unsigned width, unsigned height)
{
    EGLAttrib attrs[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_LINUX_DRM_FOURCC_EXT, format,
                         EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, offset,
                         EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                         (uint32_t)modifier, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                         (uint32_t)(modifier >> 32), EGL_NONE};
    EGLImage image;
    GLuint name = 0;

    if (modifier == DRM_FORMAT_MOD_INVALID)
        attrs[12] = EGL_NONE;
    image = eglCreateImage(e->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (image == EGL_NO_IMAGE)
        return 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    e->image_target(GL_TEXTURE_2D, image);
    eglDestroyImage(e->display, image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &name);
        return 0;
    }
    return name;
}

/** Import an exported VA plane, checking the layer and its object index. */
static GLuint import_layer(struct rdp_egl *e, const VADRMPRIMESurfaceDescriptor *d, unsigned i,
                           uint32_t format, unsigned width, unsigned height)
{
    unsigned object = d->layers[i].object_index[0];

    if (d->layers[i].num_planes != 1 || d->layers[i].drm_format != format ||
        object >= d->num_objects || object >= 4)
        return 0;
    return texture(e, d->objects[object].fd, d->layers[i].offset[0], d->layers[i].pitch[0],
                   d->objects[object].drm_format_modifier, format, width, height);
}

/** Render into both planes of a single NV12 surface. */
static int render(struct rdp_egl *e, GLuint input, VADisplay display, VASurfaceID dst, int mode,
                  unsigned width, unsigned height)
{
    VADRMPRIMESurfaceDescriptor d;
    GLuint planes[2] = {0, 0};
    unsigned i;
    int rc = -ENOTSUP;

    if (vaSyncSurface(display, dst) ||
        vaExportSurfaceHandle(display, dst, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                              VA_EXPORT_SURFACE_WRITE_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d))
        return rc;
    if (d.num_layers == 2 && d.num_objects <= 4 && d.width >= width && d.height >= height) {
        planes[0] = import_layer(e, &d, 0, DRM_FORMAT_R8, d.width, d.height);
        planes[1] = import_layer(e, &d, 1, DRM_FORMAT_GR88, d.width / 2, d.height / 2);
    }
    if (!planes[0] || !planes[1])
        goto done;
    glBindTexture(GL_TEXTURE_2D, input);
    glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
    glUniform1i(e->mode, mode);
    glUniform1i(e->width, width);
    for (i = 0; i < 2; i++) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, planes[i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            goto done;
        glViewport(0, 0, width >> i, height >> i);
        glUniform1i(e->plane, i);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    rc = glGetError() == GL_NO_ERROR ? 0 : -EIO;

done:
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glDeleteTextures(2, planes);
    for (i = 0; i < d.num_objects && i < 4; i++)
        close(d.objects[i].fd);
    return rc;
}

/** Convert a DMA-BUF desktop to encoder surfaces on the GPU. */
int rdp_egl_convert(struct rdp_egl *e, const struct rdp_frame *f, VADisplay display,
                    const VASurfaceID *dst, enum rdp_codec codec, unsigned width, unsigned height)
{
    struct binding prev;
    GLuint input;
    int rc = -ENOTSUP;

    if (f->nplanes != 1 || !bind(e, &prev))
        return rc;
    input = texture(e, f->plane[0].fd, f->plane[0].offset, f->plane[0].pitch, f->modifier, f->format,
                    f->width, f->height);
    if (input) {
        glDisable(GL_DITHER);
        glDisable(GL_BLEND);
        rc = render(e, input, display, dst[0], 0, width, height);
        if (!rc && codec != RDP_CODEC_AVC420)
            rc = render(e, input, display, dst[1], codec == RDP_CODEC_AVC444 ? 1 : 2, width, height);
        glDeleteTextures(1, &input);
    }
    restore(e, &prev);
    return rc;
}

/** Read a tiled RGB picture through EGL when only the software path remains. */
int rdp_egl_read(struct rdp_egl *e, const struct rdp_frame *f, uint8_t *pixels)
{
    struct binding prev;
    GLuint input, rgba = 0;
    int rc = -ENOTSUP;

    if (f->nplanes != 1 || !bind(e, &prev))
        return rc;
    input = texture(e, f->plane[0].fd, f->plane[0].offset, f->plane[0].pitch, f->modifier, f->format,
                    f->width, f->height);
    if (!input)
        goto done;
    glGenTextures(1, &rgba);
    glBindTexture(GL_TEXTURE_2D, rgba);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, f->width, f->height);
    glBindTexture(GL_TEXTURE_2D, input);
    glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rgba, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        goto done;
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    glUniform1i(e->mode, 3);
    glViewport(0, 0, f->width, f->height);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glReadPixels(0, 0, f->width, f->height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    rc = glGetError() == GL_NO_ERROR ? 0 : -EIO;

done:
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glDeleteTextures(1, &rgba);
    glDeleteTextures(1, &input);
    restore(e, &prev);
    return rc;
}
