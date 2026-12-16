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
EGL_PBUFFER_BIT = 1
EGL_RENDERABLE_TYPE = 0x3040
EGL_OPENGL_ES3_BIT = 0x40
EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE = range(0x3024, 0x3020, -1)
EGL_WIDTH, EGL_HEIGHT = 0x3057, 0x3056
EGL_CONTEXT_CLIENT_VERSION = 0x3098
GL_RENDERER = 0x1F01
GL_SCISSOR_TEST = 0x0C11
GL_COLOR_BUFFER_BIT = 0x4000
GL_RGBA = 0x1908
GL_UNSIGNED_BYTE = 0x1401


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


def draw(platform, device):
    """Open a pbuffer on the chosen EGL platform and return its renderer and readback."""
    ints = POINTER(c_int)
    egl = api("libEGL.so.1", [
        ("eglGetPlatformDisplay", c_void_p, c_uint, c_void_p, c_void_p),
        ("eglInitialize", c_uint, c_void_p, ints, ints),
        ("eglBindAPI", c_uint, c_uint),
        ("eglChooseConfig", c_uint, c_void_p, ints, POINTER(c_void_p), c_int, ints),
        ("eglCreatePbufferSurface", c_void_p, c_void_p, c_void_p, ints),
        ("eglCreateContext", c_void_p, c_void_p, c_void_p, c_void_p, ints),
        ("eglMakeCurrent", c_uint, c_void_p, c_void_p, c_void_p, c_void_p),
        ("eglDestroyContext", c_uint, c_void_p, c_void_p),
        ("eglDestroySurface", c_uint, c_void_p, c_void_p),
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
    ])
    display = egl.eglGetPlatformDisplay(platform, device, None)
    if not display or not egl.eglInitialize(display, None, None):
        raise RuntimeError("EGL did not initialize")
    context = surface = None
    try:
        attrs = (c_int * 13)(
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
        )
        config, count = c_void_p(), c_int()
        if not (egl.eglBindAPI(EGL_OPENGL_ES_API) and
                egl.eglChooseConfig(display, attrs, byref(config), 1, byref(count)) and count.value):
            raise RuntimeError("EGL has no RGBA pbuffer config")
        surface = egl.eglCreatePbufferSurface(
            display, config, (c_int * 5)(EGL_WIDTH, WIDTH, EGL_HEIGHT, HEIGHT, EGL_NONE))
        context = egl.eglCreateContext(
            display, config, None, (c_int * 3)(EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE))
        if not surface or not context or not egl.eglMakeCurrent(display, surface, surface, context):
            raise RuntimeError("EGL did not bind the pbuffer")
        renderer = gl.glGetString(GL_RENDERER)
        if not renderer:
            raise RuntimeError("GLES did not name its renderer")
        return renderer.decode(errors="replace"), pattern(gl)
    finally:
        egl.eglMakeCurrent(display, None, None, None)
        if context:
            egl.eglDestroyContext(display, context)
        if surface:
            egl.eglDestroySurface(display, surface)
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
