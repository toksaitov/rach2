#!/usr/bin/env python3
"""xmap.py SECONDS [CLIENTS]: map X11 windows, one after another from each
client, and wait for each to be mapped by the X server and listed by the
compositor. Ends with status 3 at the first window that is not within 40 s,
its clients and windows left as they are.

It needs tests/graphics/zoom.py beside it or on PYTHONPATH, and WAYLAND_DISPLAY,
XDG_RUNTIME_DIR and DISPLAY of a wlroots compositor with Xwayland. ENV names a
file that holds them instead, as /proc/PID/environ does. Run by root, the
clients take the account whose id XUID gives."""

import os
import select
import socket
import struct
import sys
import time

import zoom

LIMIT = 40


def session():
    """The environment of the session whose compositor is tested."""
    if "ENV" not in os.environ:
        return dict(os.environ)
    with open(os.environ["ENV"], encoding="utf-8") as f:
        return dict(x.split("=", 1) for x in f.read().split("\0") if "=" in x)


class X:
    """One connection to the X server."""

    def __init__(self, display):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect("/tmp/.X11-unix/X" + display.lstrip(":"))
        self.s.sendall(struct.pack("<BxHHHHxx", ord("l"), 11, 0, 0, 0))
        h = self.read(8)
        b = self.read(struct.unpack_from("<H", h, 6)[0] * 4)
        assert h[0] == 1, (h, b)
        self.base = struct.unpack_from("<I", b, 4)[0]
        o = 32 + (struct.unpack_from("<H", b, 16)[0] + 3 & ~3) + 8 * b[21]
        self.root = struct.unpack_from("<I", b, o)[0]
        self.visual, self.depth = struct.unpack_from("<I", b, o + 32)[0], b[o + 38]
        self.next = 0
        self.mapped = set()

    def read(self, n):
        """Read `n` bytes."""
        d = b""
        while len(d) < n:
            c = self.s.recv(n - len(d))
            if not c:
                raise EOFError("the X server closed the connection")
            d += c
        return d

    def req(self, op, data, body=b""):
        """Send the request `op` with its byte `data` and its `body`."""
        body += b"\0" * (-len(body) % 4)
        self.s.sendall(struct.pack("<BBH", op, data, 1 + len(body) // 4) + body)

    def new(self):
        """A new resource id."""
        self.next += 1
        return self.base + self.next

    def event(self, wait):
        """Take one message within `wait` seconds."""
        if not select.select([self.s], [], [], wait)[0]:
            return
        e = self.read(32)
        k = e[0] & 127
        if k == 1:
            self.read(struct.unpack_from("<I", e, 4)[0] * 4)
        elif k == 0:
            print("x error", e.hex(), flush=True)
        elif k == 19:
            self.mapped.add(struct.unpack_from("<I", e, 8)[0])


def client(k, up, ack, end, display):
    """Map windows as client `k` until `end`, every other one by a second
    connection; `up` takes what came of each, `ack` the names listed."""
    if os.getuid() == 0:
        os.setuid(int(os.environ["XUID"]))
    a, b = X(display), X(display)
    i = 0
    while time.monotonic() < end:
        i += 1
        name = "w.%d.%d" % (k, i)
        w, gc = a.new(), a.new()
        a.req(1, a.depth, struct.pack("<IIhhHHHHIIII", w, a.root, 0, 0, 700, 440, 0, 1,
                                      a.visual, 0x802, 0x202020, 0x20000))
        a.req(18, 0, struct.pack("<IIIB3xI", w, 39, 31, 8, len(name)) + name.encode())
        c = b"xmap\0xmap\0"
        a.req(18, 0, struct.pack("<IIIB3xI", w, 67, 31, 8, len(c)) + c)
        a.req(55, 0, struct.pack("<III", gc, w, 0))
        t = time.monotonic()
        if i % 2:
            a.req(8, 0, struct.pack("<I", w))
        else:
            a.req(43, 0)
            a.event(LIMIT)
            b.req(8, 0, struct.pack("<I", w))
        for y in range(0, 440, 88):
            a.req(72, 2, struct.pack("<IIHHhhBBxx", w, gc, 700, 88, 0, y, 0, a.depth) +
                  b"\x40\x80\xc0\0" * (700 * 88))
        listed = False
        while not (listed and w in a.mapped):
            if time.monotonic() - t > LIMIT:
                os.write(up, ("MISSING %s window %#x mapped %s listed %s\n" %
                              (name, w, w in a.mapped, listed)).encode())
                time.sleep(1e6)
            if select.select([a.s, ack], [], [], 1)[0]:
                a.event(0)
                if select.select([ack], [], [], 0)[0]:
                    listed = listed or os.read(ack, 64).decode().split("\n")[-2] == name
        a.mapped.clear()
        os.write(up, ("ok %.3f\n" % (time.monotonic() - t)).encode())
        a.req(4, 0, struct.pack("<I", w))
    os.write(up, b"end\n")


def main():
    """Run the clients and tell each which of its windows are listed."""
    end = time.monotonic() + float(sys.argv[1])
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    env = session()
    r, up = os.pipe()
    acks = []
    for k in range(n):
        ar, aw = os.pipe()
        if os.fork() == 0:
            try:
                client(k, up, ar, end, env["DISPLAY"])
            except BaseException as e:
                os.write(up, ("MISSING client %d: %r\n" % (k, e)).encode())
            os._exit(0)
        os.close(ar)
        acks.append(aw)
    desk = zoom.Desktop({k: env[k] for k in ("XDG_RUNTIME_DIR", "WAYLAND_DISPLAY")})
    seen, times, left, buf = set(), [], n, b""
    while left:
        ready = select.select([desk.wl.sock, r], [], [], 1)[0]
        if desk.wl.sock in ready:
            desk.wl.dispatch(0)
        for top in list(desk.tops.values()):
            t = top["title"]
            if t.startswith("w.") and t not in seen:
                seen.add(t)
                os.write(acks[int(t.split(".")[1])], (t + "\n").encode())
        if r in ready:
            buf += os.read(r, 65536)
            *lines, buf = buf.split(b"\n")
            for line in lines:
                line = line.decode()
                if line.startswith("ok"):
                    times.append(float(line[3:]))
                elif line == "end":
                    left -= 1
                else:
                    print(line, "after %d windows, %s" % (len(times), time.strftime("%T")),
                          flush=True)
                    os._exit(3)
    times.sort()
    print("xmap: %d windows, none missing; middle %.3f s, longest %.3f s" %
          (len(times), times[len(times) // 2], times[-1]))


main()
