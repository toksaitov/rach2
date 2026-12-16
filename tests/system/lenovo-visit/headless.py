#!/usr/bin/env python3
"""Draw and read a 1366x768 GLES pattern without a window or an output."""

from ctypes import (
    CDLL, POINTER, byref, c_char_p, c_float, c_int, c_uint, c_void_p, create_string_buffer,
)
import os
import sys


WIDTH = 1366
HEIGHT = 768
EGL_NONE = 0x3038
EGL_PLATFORM_GBM = 0x31D7
EGL_PLATFORM_SURFACELESS = 0x31DD
EGL_OPENGL_ES_API = 0x30A0
EGL_SURFACE_TYPE = 0x3033
EGL_RENDERABLE_TYPE = 0x3040
EGL_OPENGL_ES3_BIT = 0x40
EGL_CONTEXT_CLIENT_VERSION = 0x3098
GL_RENDERER = 0x1F01
GL_SCISSOR_TEST = 0x0C11
GL_COLOR_BUFFER_BIT = 0x4000
GL_RGBA = 0x1908
GL_UNSIGNED_BYTE = 0x1401
GL_RGBA8 = 0x8058
GL_FRAMEBUFFER = 0x8D40
GL_RENDERBUFFER = 0x8D41
GL_COLOR_ATTACHMENT0 = 0x8CE0
GL_FRAMEBUFFER_COMPLETE = 0x8CD5


def api(library, signatures):
    """Open a driver library and give each function its C signature."""
    lib = CDLL(library)
    for name, result, *args in signatures:
        fn = getattr(lib, name)
        fn.argtypes = args
        fn.restype = result
    return lib


def pattern(gl):
    """Check every pixel of the four scissored colour rectangles."""
    colors = [(1, 0, 0, 1), (0, 1, 0, 1), (0, 0, 1, 1), (1, 1, 1, 1)]
    w, h = WIDTH // 2, HEIGHT // 2
    gl.glEnable(GL_SCISSOR_TEST)
    for i, color in enumerate(colors):
        gl.glScissor((i % 2) * w, (i // 2) * h, w, h)
        gl.glClearColor(*color)
        gl.glClear(GL_COLOR_BUFFER_BIT)
    pixels = create_string_buffer(WIDTH * HEIGHT * 4)
    gl.glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
    if gl.glGetError():
        raise RuntimeError("GLES draw or read failed")
    expected = [bytes(c * 255 for c in color) * w for color in colors]
    return pixels.raw == (expected[0] + expected[1]) * h + (expected[2] + expected[3]) * h


def target(gl):
    """Bind a renderbuffer of the pattern's size as the context's target."""
    names = (c_uint * 1)()
    gl.glGenRenderbuffers(1, names)
    gl.glBindRenderbuffer(GL_RENDERBUFFER, names[0])
    gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, WIDTH, HEIGHT)
    buffer = names[0]
    gl.glGenFramebuffers(1, names)
    gl.glBindFramebuffer(GL_FRAMEBUFFER, names[0])
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, buffer)
    if gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE:
        raise RuntimeError("GLES did not complete the framebuffer")


def draw(platform, device):
    """Draw on the chosen EGL platform and return its renderer and readback.

    The context has no surface: Mesa's GBM platform offers window configs
    alone, so a pbuffer is refused there on every GPU.
    """
    ints = POINTER(c_int)
    egl = api("libEGL.so.1", [
        ("eglGetPlatformDisplay", c_void_p, c_uint, c_void_p, c_void_p),
        ("eglInitialize", c_uint, c_void_p, ints, ints),
        ("eglBindAPI", c_uint, c_uint),
        ("eglChooseConfig", c_uint, c_void_p, ints, POINTER(c_void_p), c_int, ints),
        ("eglCreateContext", c_void_p, c_void_p, c_void_p, c_void_p, ints),
        ("eglMakeCurrent", c_uint, c_void_p, c_void_p, c_void_p, c_void_p),
        ("eglDestroyContext", c_uint, c_void_p, c_void_p),
        ("eglTerminate", c_uint, c_void_p),
    ])
    gl = api("libGLESv2.so.2", [
        ("glGetString", c_char_p, c_uint),
        ("glEnable", None, c_uint),
        ("glScissor", None, c_int, c_int, c_int, c_int),
        ("glClearColor", None, c_float, c_float, c_float, c_float),
        ("glClear", None, c_uint),
        ("glReadPixels", None, c_int, c_int, c_int, c_int, c_uint, c_uint, c_void_p),
        ("glGetError", c_uint),
        ("glGenRenderbuffers", None, c_int, POINTER(c_uint)),
        ("glBindRenderbuffer", None, c_uint, c_uint),
        ("glRenderbufferStorage", None, c_uint, c_uint, c_int, c_int),
        ("glGenFramebuffers", None, c_int, POINTER(c_uint)),
        ("glBindFramebuffer", None, c_uint, c_uint),
        ("glFramebufferRenderbuffer", None, c_uint, c_uint, c_uint, c_uint),
        ("glCheckFramebufferStatus", c_uint, c_uint),
    ])
    display = egl.eglGetPlatformDisplay(platform, device, None)
    if not display or not egl.eglInitialize(display, None, None):
        raise RuntimeError("EGL did not initialize")
    context = None
    try:
        attrs = (c_int * 5)(EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE)
        config, count = c_void_p(), c_int()
        if not (egl.eglBindAPI(EGL_OPENGL_ES_API) and
                egl.eglChooseConfig(display, attrs, byref(config), 1, byref(count)) and count.value):
            raise RuntimeError("EGL has no GLES 3 config")
        context = egl.eglCreateContext(
            display, config, None, (c_int * 3)(EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE))
        if not context or not egl.eglMakeCurrent(display, None, None, context):
            raise RuntimeError("EGL did not bind a context without a surface")
        target(gl)
        renderer = gl.glGetString(GL_RENDERER)
        if not renderer:
            raise RuntimeError("GLES did not name its renderer")
        return renderer.decode(errors="replace"), pattern(gl)
    finally:
        egl.eglMakeCurrent(display, None, None, None)
        if context:
            egl.eglDestroyContext(display, context)
        egl.eglTerminate(display)


def render_node(path):
    """Create a GBM device on the render node and release it after the draw."""
    gbm = api("libgbm.so.1", [
        ("gbm_create_device", c_void_p, c_int),
        ("gbm_device_destroy", None, c_void_p),
    ])
    fd = os.open(path, os.O_RDWR)
    try:
        device = gbm.gbm_create_device(fd)
        if not device:
            raise RuntimeError("GBM did not open the render node")
        try:
            return draw(EGL_PLATFORM_GBM, device)
        finally:
            gbm.gbm_device_destroy(device)
    finally:
        os.close(fd)


def main():
    """Report the renderer and complete readback, with a software rehearsal mode."""
    if len(sys.argv) != 2:
        sys.exit("usage: headless.py RENDER-NODE|software")
    choice = sys.argv[1]
    try:
        if choice == "software":
            os.environ["LIBGL_ALWAYS_SOFTWARE"] = "1"
            renderer, match = draw(EGL_PLATFORM_SURFACELESS, None)
        else:
            renderer, match = render_node(choice)
    except (OSError, RuntimeError) as err:
        sys.exit(f"headless: {err}")
    print(f"headless: {renderer}: {WIDTH}x{HEIGHT} readback {'matched' if match else 'differed'}")
    return 0 if match else 1


if __name__ == "__main__":
    sys.exit(main())
