# xtest.py: drive an X display by XTEST, as a person at its keyboard and
# pointer would, and list its windows, for a desktop that nobody sees.
#
#   python3 xtest.py COMMAND [ARG...] [-- COMMAND [ARG...]]...
#
# Commands, run in order on $DISPLAY:
#
#   windows             each mapped top-level window: id, x, y, width, height
#                       and title
#   move X Y            put the pointer at X, Y of the screen
#   rel DX DY [N]       move the pointer by DX, DY, N times, 1 unless given,
#                       as a mouse does, for a game that reads its motion
#   click X Y [BUTTON]  move there and press and release BUTTON, 1 unless given
#   double X Y          move there and click button 1 twice
#   key SPEC...         press each SPEC in turn: a keysym name such as Return,
#                       Tab, Escape or F4, or one joined to modifiers by +, as
#                       ctrl+shift+a or alt+F4
#   type TEXT           type TEXT, which is printable ASCII, on a US layout
#   hold SPEC SECONDS   hold SPEC's key down for SECONDS
#   sleep SECONDS       wait
#
# It uses libX11 and libXtst through ctypes, so it needs no program of its
# own on the machine: LIBX11 and LIBXTST name the libraries when the loader
# does not find them. Exit 0; 1 when the display or a key cannot be had; 2
# for a wrong usage.

import ctypes
import ctypes.util
import os
import sys
import time

MODIFIERS = {
    "ctrl": "Control_L",
    "control": "Control_L",
    "shift": "Shift_L",
    "alt": "Alt_L",
    "super": "Super_L",
}
PAUSE = 0.05


def library(variable, name):
    """Load the shared library that VARIABLE names, or NAME through the
    loader's search."""
    path = os.environ.get(variable) or ctypes.util.find_library(name)
    if not path:
        sys.exit("xtest: no lib%s; give its path in %s" % (name, variable))
    return ctypes.CDLL(path)


x11 = library("LIBX11", "X11")
xtst = library("LIBXTST", "Xtst")
x11.XOpenDisplay.restype = ctypes.c_void_p
x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
x11.XDefaultRootWindow.restype = ctypes.c_ulong
x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
x11.XStringToKeysym.restype = ctypes.c_ulong
x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
x11.XKeysymToKeycode.restype = ctypes.c_ubyte
x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
x11.XkbKeycodeToKeysym.restype = ctypes.c_ulong
x11.XkbKeycodeToKeysym.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_int, ctypes.c_int]
x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
x11.XQueryTree.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
                           ctypes.POINTER(ctypes.c_ulong),
                           ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)),
                           ctypes.POINTER(ctypes.c_uint)]
x11.XFree.argtypes = [ctypes.c_void_p]
x11.XInternAtom.restype = ctypes.c_ulong
x11.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
x11.XGetWindowProperty.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_long,
                                   ctypes.c_long, ctypes.c_int, ctypes.c_ulong,
                                   ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int),
                                   ctypes.POINTER(ctypes.c_ulong),
                                   ctypes.POINTER(ctypes.c_ulong),
                                   ctypes.POINTER(ctypes.c_void_p)]
x11.XTranslateCoordinates.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_int,
                                      ctypes.c_int, ctypes.POINTER(ctypes.c_int),
                                      ctypes.POINTER(ctypes.c_int),
                                      ctypes.POINTER(ctypes.c_ulong)]
xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
xtst.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
xtst.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                      ctypes.c_ulong]
xtst.XTestFakeRelativeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                              ctypes.c_ulong]


class XWindowAttributes(ctypes.Structure):
    """The fields of Xlib's XWindowAttributes up to map_state, which is all
    that is read; the buffer is made larger than the whole structure."""
    _fields_ = [("x", ctypes.c_int), ("y", ctypes.c_int), ("width", ctypes.c_int),
                ("height", ctypes.c_int), ("border_width", ctypes.c_int),
                ("depth", ctypes.c_int), ("visual", ctypes.c_void_p),
                ("root", ctypes.c_ulong), ("class_", ctypes.c_int),
                ("bit_gravity", ctypes.c_int), ("win_gravity", ctypes.c_int),
                ("backing_store", ctypes.c_int), ("backing_planes", ctypes.c_ulong),
                ("backing_pixel", ctypes.c_ulong), ("save_under", ctypes.c_int),
                ("colormap", ctypes.c_ulong), ("map_installed", ctypes.c_int),
                ("map_state", ctypes.c_int), ("pad", ctypes.c_char * 256)]


x11.XGetWindowAttributes.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                     ctypes.POINTER(XWindowAttributes)]

display = x11.XOpenDisplay(None)
if not display:
    sys.exit("xtest: cannot open display %s" % os.environ.get("DISPLAY", "(unset)"))
root = x11.XDefaultRootWindow(display)


def flush():
    """Send what is queued and wait until the server has done it."""
    x11.XSync(display, 0)
    time.sleep(PAUSE)


def keycode(name):
    """The keycode of keysym NAME, and whether Shift must be held for it."""
    keysym = x11.XStringToKeysym(name.encode())
    if keysym == 0 and len(name) == 1:
        keysym = ord(name)
    code = x11.XKeysymToKeycode(display, keysym) if keysym else 0
    if code == 0:
        sys.exit("xtest: no key for %r" % name)
    return code, x11.XkbKeycodeToKeysym(display, code, 0, 0) != keysym


def press(spec, seconds=0.0):
    """Press SPEC, modifiers first, and release it after SECONDS."""
    parts = spec.split("+")
    codes = [keycode(MODIFIERS.get(p.lower(), p))[0] for p in parts[:-1]]
    code, shifted = keycode(parts[-1])
    if shifted:
        codes.append(keycode("Shift_L")[0])
    for c in codes:
        xtst.XTestFakeKeyEvent(display, c, 1, 0)
    xtst.XTestFakeKeyEvent(display, code, 1, 0)
    flush()
    time.sleep(seconds)
    xtst.XTestFakeKeyEvent(display, code, 0, 0)
    for c in reversed(codes):
        xtst.XTestFakeKeyEvent(display, c, 0, 0)
    flush()


def move(x, y):
    """Put the pointer at X, Y of the screen."""
    xtst.XTestFakeMotionEvent(display, -1, x, y, 0)
    flush()


def click(button):
    """Press and release BUTTON where the pointer is."""
    xtst.XTestFakeButtonEvent(display, button, 1, 0)
    flush()
    xtst.XTestFakeButtonEvent(display, button, 0, 0)
    flush()


def title(window):
    """The window's _NET_WM_NAME, or its WM_NAME, or the empty string."""
    for atom, kind in (("_NET_WM_NAME", "UTF8_STRING"), ("WM_NAME", "STRING")):
        actual = ctypes.c_ulong()
        fmt = ctypes.c_int()
        count = ctypes.c_ulong()
        after = ctypes.c_ulong()
        data = ctypes.c_void_p()
        if x11.XGetWindowProperty(display, window, x11.XInternAtom(display, atom.encode(), 0),
                                  0, 1024, 0, 0, ctypes.byref(actual), ctypes.byref(fmt),
                                  ctypes.byref(count), ctypes.byref(after),
                                  ctypes.byref(data)) == 0 and data.value:
            text = ctypes.string_at(data.value, count.value).decode("utf-8", "replace")
            x11.XFree(data)
            if text:
                return text
    return ""


def windows():
    """Print each mapped child of the root window that has a title."""
    parent = ctypes.c_ulong()
    top = ctypes.c_ulong()
    children = ctypes.POINTER(ctypes.c_ulong)()
    count = ctypes.c_uint()
    x11.XQueryTree(display, root, ctypes.byref(top), ctypes.byref(parent),
                   ctypes.byref(children), ctypes.byref(count))
    for i in range(count.value):
        window = children[i]
        attributes = XWindowAttributes()
        if not x11.XGetWindowAttributes(display, window, ctypes.byref(attributes)):
            continue
        if attributes.map_state != 2:
            continue
        x = ctypes.c_int()
        y = ctypes.c_int()
        child = ctypes.c_ulong()
        x11.XTranslateCoordinates(display, window, root, 0, 0, ctypes.byref(x), ctypes.byref(y),
                                  ctypes.byref(child))
        print("0x%x %d %d %d %d %s" % (window, x.value, y.value, attributes.width,
                                       attributes.height, title(window)))
    if children:
        x11.XFree(children)


def run(words):
    """Run one command and its arguments."""
    command, args = words[0], words[1:]
    try:
        if command == "windows" and not args:
            windows()
        elif command == "move" and len(args) == 2:
            move(int(args[0]), int(args[1]))
        elif command == "rel" and len(args) in (2, 3):
            for _ in range(int(args[2]) if len(args) == 3 else 1):
                xtst.XTestFakeRelativeMotionEvent(display, int(args[0]), int(args[1]), 0)
                flush()
        elif command == "click" and len(args) in (2, 3):
            move(int(args[0]), int(args[1]))
            click(int(args[2]) if len(args) == 3 else 1)
        elif command == "double" and len(args) == 2:
            move(int(args[0]), int(args[1]))
            click(1)
            click(1)
        elif command == "key" and args:
            for spec in args:
                press(spec)
        elif command == "type" and len(args) == 1:
            for character in args[0]:
                press("space" if character == " " else character)
        elif command == "hold" and len(args) == 2:
            press(args[0], float(args[1]))
        elif command == "sleep" and len(args) == 1:
            time.sleep(float(args[0]))
        else:
            raise ValueError
    except ValueError:
        print("xtest: bad command: %s" % " ".join(words), file=sys.stderr)
        sys.exit(2)


def main():
    """Split the arguments at each -- and run the commands in turn."""
    words = []
    for word in sys.argv[1:] + ["--"]:
        if word == "--":
            if words:
                run(words)
            words = []
        else:
            words.append(word)


main()
