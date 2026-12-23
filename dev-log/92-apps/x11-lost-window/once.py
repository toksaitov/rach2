#!/usr/bin/env python3
"""once.py TURNS [GAP [WAIT]]: does the compositor show a window that is drawn
once?

Each turn connects a new X11 client, maps one window, sends nothing more and
gives the compositor WAIT seconds, 5 by default, to list it. The client then
leaves, and the next comes after GAP seconds, 0 by default. labwc ends its
Xwayland 10 s after the last client, so with a GAP of 11.2 each client
connects while a new Xwayland starts. A line for each turn, and status 1 when
a window was missing.

It needs tests/graphics/zoom.py on PYTHONPATH, and WAYLAND_DISPLAY,
XDG_RUNTIME_DIR and DISPLAY of a wlroots compositor with Xwayland. ENV names a
file that holds them instead, as /proc/PID/environ does. Run by root, the
client connects as the account whose id XUID gives."""

import os
import socket
import struct
import sys
import time

sys.dont_write_bytecode = True
import zoom  # noqa: E402  pylint: disable=wrong-import-position


def session():
    """The environment of the session whose compositor is tested."""
    if "ENV" not in os.environ:
        return dict(os.environ)
    with open(os.environ["ENV"], encoding="utf-8") as f:
        return dict(x.split("=", 1) for x in f.read().split("\0") if "=" in x)


def take(s, n):
    """Read exactly `n` bytes of the socket `s`."""
    b = b""
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d:
            raise EOFError("the X server closed the connection")
        b += d
    return b


def show(display, name):
    """Connect to `display`, map one window titled `name` and return the
    connection."""
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(30)
    if os.getuid() == 0:
        os.seteuid(int(os.environ.get("XUID", "0")))
    try:
        s.connect("/tmp/.X11-unix/X" + display.lstrip(":"))
    finally:
        os.seteuid(os.getuid())
    s.sendall(struct.pack("<BxHHHHxx", ord("l"), 11, 0, 0, 0))
    head = take(s, 8)
    more = take(s, struct.unpack_from("<H", head, 6)[0] * 4)
    if head[0] != 1:
        raise EOFError("the X server refused the client: %r" % more[:60])
    screen = 32 + (struct.unpack_from("<H", more, 16)[0] + 3 & ~3) + 8 * more[21]
    w = struct.unpack_from("<I", more, 4)[0] + 1
    title = name.encode() + b"\0" * (-len(name) % 4)
    s.sendall(
        struct.pack("<BBHIIhhHHHHIII", 1, 0, 9, w, struct.unpack_from("<I", more, screen)[0],
                    0, 0, 300, 200, 0, 1, 0, 2, 0x4080C0) +
        struct.pack("<BBHIIIB3xI", 18, 0, 6 + len(title) // 4, w, 39, 31, 8, len(name)) + title +
        struct.pack("<BBHI", 8, 0, 2, w))
    return s


def main():
    """Run the turns."""
    turns = int(sys.argv[1])
    gap = float(sys.argv[2]) if len(sys.argv) > 2 else 0
    wait = float(sys.argv[3]) if len(sys.argv) > 3 else 5
    env = session()
    desk = zoom.Desktop({k: env[k] for k in ("XDG_RUNTIME_DIR", "WAYLAND_DISPLAY")})
    missing = 0
    for turn in range(1, turns + 1):
        name = "once-%d" % turn
        s = show(env["DISPLAY"], name)
        start = time.monotonic()
        while not any(t["title"] == name for t in desk.tops.values()):
            if time.monotonic() - start > wait:
                missing += 1
                print("%s: MISSING after %.0f s" % (name, wait), flush=True)
                break
            desk.wl.dispatch(0.1)
        else:
            print("%s: listed after %.0f ms" % (name, (time.monotonic() - start) * 1e3), flush=True)
        s.close()
        end = time.monotonic() + gap
        while time.monotonic() < end:
            desk.wl.dispatch(0.1)
    print("once: %d of %d windows missing" % (missing, turns))
    return missing > 0


if __name__ == "__main__":
    sys.exit(main())
