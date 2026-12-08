#!/usr/bin/python3
"""Read and drive a desktop session for the stack's native cases.

    deskprobe.py run PID COMMAND [ARGUMENT...]
    deskprobe.py keys NODE WORD...
    deskprobe.py toplevels
    deskprobe.py pattern PNG
    deskprobe.py differ PNG PNG
    deskprobe.py rms FILE
    deskprobe.py bus session|system
    deskprobe.py links BINARY

xfce.sh, desktops.sh, mic.sh and zoom.sh of this directory call it on the
Lenovo, as root unless a line below says otherwise:

run        run COMMAND as the user of process PID, with PID's groups and
           environment, so that it reaches PID's Wayland socket, session bus
           and PulseAudio as a program of PID's session does
keys       write key presses to the keyboard's event device NODE, which the
           kernel gives its readers as Linux's input_inject_event does. A
           WORD is a key's name (super, enter, esc, tab, space, up, down,
           left, right), `text:STRING`, whose letters, digits and blanks are
           typed one key each, `hold:NAME+NAME...`, the keys pressed in order
           and released in reverse, or `wait:SECONDS`
toplevels  as a client of the session's compositor, print one line
           `toplevel APP_ID<TAB>TITLE` for each window it lists through
           wlr-foreign-toplevel-management, which labwc and Sway have
pattern    find the screencast test client's pattern in the capture PNG and
           print `pattern: step S votes V others O box X,Y WxH`, the place
           of the samples that read as the step, or `pattern: none`
differ     print `differ: N of TOTAL pixels, box X,Y WxH` for two captures
           of one size, the pixels whose colour is not the same in both
rms        print the level of FILE, signed 16-bit little-endian stereo:
           `rms: frames N stereo D left D right D peak P`, each D in dBFS as
           20 log10(max(1, RMS) / 32768), so that digital silence reads
           -90.309
bus        as a client of the session bus or the system bus, print `id GUID`,
           the bus's own id, and `conn NAME PID EXE` for each connection
links      print `node ID CLASS NAME` for each PipeWire node of a process
           whose binary is BINARY and `link OUT_ID OUT_BINARY IN_ID STATE`
           for each link into one, OUT_BINARY the binary of the process
           whose node feeds it, read from pw-dump

Each uses Python's standard library alone, but `bus`, which uses GLib's
bindings as the session's own scripts do.
"""
import json
import math
import os
import socket
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True

# Linux's key codes (include/uapi/linux/input-event-codes.h).
KEYS = {
    "esc": 1, "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9,
    "9": 10, "0": 11, "-": 12, "tab": 15, "q": 16, "w": 17, "e": 18, "r": 19,
    "t": 20, "y": 21, "u": 22, "i": 23, "o": 24, "p": 25, "enter": 28,
    "ctrl": 29, "a": 30, "s": 31, "d": 32, "f": 33, "g": 34, "h": 35,
    "j": 36, "k": 37, "l": 38, "shift": 42, "z": 44, "x": 45, "c": 46,
    "v": 47, "b": 48, "n": 49, "m": 50, ".": 52, "alt": 56, "space": 57,
    "up": 103, "left": 105, "right": 106, "down": 108, "super": 125,
}
EV_SYN, EV_KEY = 0, 1
# struct input_event of a 64-bit kernel: two longs of time, type, code, value.
EVENT = struct.Struct("@qqHHi")


def fail(text):
    """Print `text` as a diagnostic and exit 1."""
    sys.exit("deskprobe: %s" % text)


def run(pid, argv):
    """Replace this process with `argv` as process `pid`'s user.

    The command gets `pid`'s environment, uid, gid and supplementary groups,
    read from /proc, and the caller's working directory and descriptors.
    """
    try:
        with open("/proc/%s/environ" % pid, "rb") as f:
            pairs = [e.split(b"=", 1) for e in f.read().split(b"\0") if b"=" in e]
        with open("/proc/%s/status" % pid) as f:
            status = dict(line.rstrip("\n").split(":\t", 1) for line in f if ":\t" in line)
    except OSError as e:
        fail("process %s: %s" % (pid, e.strerror))
    env = {os.fsdecode(k): os.fsdecode(v) for k, v in pairs}
    uid, gid = int(status["Uid"].split()[1]), int(status["Gid"].split()[1])
    os.setgroups([int(g) for g in status.get("Groups", "").split()])
    os.setgid(gid)
    os.setuid(uid)
    try:
        os.execvpe(argv[0], argv, env)
    except OSError as e:
        fail("%s: %s" % (argv[0], e.strerror))


def key_code(name):
    """Return the key code of `name`, or fail."""
    code = KEYS.get(name)
    if code is None:
        fail("keys: no key named %r" % name)
    return code


def keys(node, words):
    """Write the key presses `words` describe to the event device `node`."""
    def put(fd, code, value):
        """Write one key event and its report's end."""
        os.write(fd, EVENT.pack(0, 0, EV_KEY, code, value) + EVENT.pack(0, 0, EV_SYN, 0, 0))
        time.sleep(0.03)

    def tap(fd, name):
        """Press and release the key `name`."""
        code = key_code(name)
        put(fd, code, 1)
        put(fd, code, 0)

    fd = os.open(node, os.O_WRONLY)
    try:
        for word in words:
            if word.startswith("text:"):
                for ch in word[5:]:
                    if ch.isupper():
                        put(fd, KEYS["shift"], 1)
                        tap(fd, ch.lower())
                        put(fd, KEYS["shift"], 0)
                    else:
                        tap(fd, "space" if ch == " " else ch)
            elif word.startswith("hold:"):
                held = [key_code(name) for name in word[5:].split("+")]
                for code in held:
                    put(fd, code, 1)
                for code in reversed(held):
                    put(fd, code, 0)
            elif word.startswith("wait:"):
                time.sleep(float(word[5:]))
            else:
                tap(fd, word)
    finally:
        os.close(fd)


class Wayland:
    """A Wayland connection that speaks the wire format alone."""

    def __init__(self):
        runtime = os.environ.get("XDG_RUNTIME_DIR")
        display = os.environ.get("WAYLAND_DISPLAY")
        if not runtime or not display:
            fail("toplevels: no XDG_RUNTIME_DIR or WAYLAND_DISPLAY in the environment")
        path = display if display.startswith("/") else os.path.join(runtime, display)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.sock.connect(path)
        except OSError as e:
            fail("toplevels: %s: %s" % (path, e.strerror))
        self.buf = b""
        self.next_id = 2

    def new_id(self):
        """Take the next object id of the client's range."""
        self.next_id += 1
        return self.next_id - 1

    def send(self, obj, opcode, body=b""):
        """Send the request `opcode` of object `obj` with arguments `body`."""
        self.sock.sendall(struct.pack("<IHH", obj, opcode, 8 + len(body)) + body)

    def event(self):
        """Read one event: its object, opcode and arguments."""
        while True:
            if len(self.buf) >= 8:
                obj, opcode, size = struct.unpack_from("<IHH", self.buf)
                if size < 8:
                    fail("toplevels: an event of %d bytes" % size)
                if len(self.buf) >= size:
                    body, self.buf = self.buf[8:size], self.buf[size:]
                    return obj, opcode, body
            data = self.sock.recv(65536)
            if not data:
                fail("toplevels: the compositor closed the connection")
            self.buf += data


def wl_string(text):
    """Encode `text` as a Wayland string argument."""
    raw = text.encode("utf-8") + b"\0"
    return struct.pack("<I", len(raw)) + raw + b"\0" * (-len(raw) % 4)


def wl_text(body, at=0):
    """Decode the string argument at `at` of `body`; give it and the next offset."""
    (size,) = struct.unpack_from("<I", body, at)
    text = body[at + 4:at + 4 + max(size - 1, 0)].decode("utf-8", "replace")
    return text, at + 4 + size + (-size % 4)


def toplevels():
    """Print each toplevel the compositor lists, its app id and its title."""
    manager_name = "zwlr_foreign_toplevel_manager_v1"
    wl = Wayland()
    registry, manager, handles = wl.new_id(), None, {}

    def roundtrip():
        """Sync with the compositor, handling every event that comes before."""
        nonlocal manager
        callback = wl.new_id()
        wl.send(1, 0, struct.pack("<I", callback))
        while True:
            obj, opcode, body = wl.event()
            if obj == callback:
                return
            if obj == 1 and opcode == 0:
                _, code = struct.unpack_from("<II", body)
                fail("toplevels: protocol error %d: %s" % (code, wl_text(body, 8)[0]))
            elif obj == registry and opcode == 0:
                (name,) = struct.unpack_from("<I", body)
                interface, at = wl_text(body, 4)
                if interface == manager_name and manager is None:
                    manager = wl.new_id()
                    wl.send(registry, 0, struct.pack("<I", name) + wl_string(interface)
                            + struct.pack("<II", 1, manager))
            elif manager is not None and obj == manager and opcode == 0:
                (handle,) = struct.unpack_from("<I", body)
                handles[handle] = ["", ""]
            elif obj in handles and opcode in (0, 1):
                handles[obj][opcode] = wl_text(body)[0]
            elif obj in handles and opcode == 6:
                del handles[obj]

    wl.send(1, 1, struct.pack("<I", registry))
    roundtrip()
    if manager is None:
        fail("toplevels: the compositor has no %s" % manager_name)
    # One turn announces the handles and a second their titles and app ids.
    roundtrip()
    roundtrip()
    for title, app_id in handles.values():
        print("toplevel %s\t%s" % (app_id, title))


def png_rows(path):
    """Give the width, the height and the RGB rows of the PNG at `path`."""
    here = os.path.dirname(os.path.abspath(__file__))
    sys.path.insert(0, here)
    try:
        import frame  # tests/graphics/runners/frame.py, staged beside this file
    except ImportError:
        fail("no frame.py beside %s" % __file__)
    return frame.rows(path)


def classify(r, g, b):
    """Read a colour as pattern.h's pattern_classify does: (kind, step) or None."""
    if b == (r * 73 + g * 151 + 0x3c) & 255:
        return 0, r | g << 8
    r, g = r ^ 255, g ^ 255
    if b == ((r * 73 + g * 151 + 0x3c) & 255) ^ 0xa5:
        return 1, r | g << 8
    return None


def pattern(path):
    """Find the test client's pattern in a capture, as pattern_read does."""
    cell, stride = 32, 8
    width, height, rows = png_rows(path)
    votes, places = {}, {}
    for y in range(0, height, stride):
        row = rows[y]
        for x in range(0, width - cell, stride):
            a = classify(*row[3 * x:3 * x + 3])
            if a is None:
                continue
            b = classify(*row[3 * (x + cell):3 * (x + cell) + 3])
            if b is None or b[0] == a[0] or b[1] != a[1]:
                continue
            votes[a[1]] = votes.get(a[1], 0) + 1
            places.setdefault(a[1], []).append((x, y))
    if not votes:
        print("pattern: none")
        return 1
    step = max(votes, key=votes.get)
    if votes[step] < 64:
        print("pattern: none: the most votes for one step is %d" % votes[step])
        return 1
    xs = [x for x, _ in places[step]]
    ys = [y for _, y in places[step]]
    # A sample stands for the pixels up to the next one, and the last of a
    # row was matched with the square to its right.
    print("pattern: step %d votes %d others %d box %d,%d %dx%d" % (
        step, votes[step], sum(votes.values()) - votes[step], min(xs), min(ys),
        max(xs) - min(xs) + cell + stride, max(ys) - min(ys) + stride))
    return 0


def differ(first, second):
    """Count the pixels that differ between two captures of one size."""
    w1, h1, rows1 = png_rows(first)
    w2, h2, rows2 = png_rows(second)
    if (w1, h1) != (w2, h2):
        fail("differ: %dx%d and %dx%d" % (w1, h1, w2, h2))
    count, box = 0, [w1, h1, -1, -1]
    for y in range(h1):
        a, b = rows1[y], rows2[y]
        if a == b:
            continue
        for x in range(w1):
            if a[3 * x:3 * x + 3] != b[3 * x:3 * x + 3]:
                count += 1
                box = [min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y)]
    if count == 0:
        print("differ: 0 of %d pixels" % (w1 * h1))
    else:
        print("differ: %d of %d pixels, box %d,%d %dx%d" % (
            count, w1 * h1, box[0], box[1], box[2] - box[0] + 1, box[3] - box[1] + 1))
    return 0


def rms(path):
    """Print the level of a recording of signed 16-bit stereo frames."""
    def dbfs(total, count):
        """The level of `count` samples whose squares sum to `total`."""
        value = math.sqrt(total / count) if count else 0.0
        return 20 * math.log10(max(1.0, value) / 32768)

    with open(path, "rb") as f:
        data = f.read()
    frames = len(data) // 4
    left = right = 0
    peak = 0
    for l, r in struct.iter_unpack("<hh", data[:frames * 4]):
        left += l * l
        right += r * r
        peak = max(peak, abs(l), abs(r))
    print("rms: frames %d stereo %.3f left %.3f right %.3f peak %d" % (
        frames, dbfs(left + right, 2 * frames), dbfs(left, frames), dbfs(right, frames), peak))
    return 0


def bus(which):
    """Print the bus's id and the process of each of its connections."""
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib

    if which not in ("session", "system"):
        fail("bus: session or system, not %s" % which)
    kind = Gio.BusType.SESSION if which == "session" else Gio.BusType.SYSTEM
    try:
        conn = Gio.bus_get_sync(kind, None)
    except GLib.Error as e:
        fail("bus: %s: %s" % (which, e.message))

    def call(method, args=None, reply=None):
        """Call a method of the bus driver and return its first result."""
        return conn.call_sync(
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", method,
            args, GLib.VariantType(reply), Gio.DBusCallFlags.NONE, -1, None).unpack()[0]

    print("id %s" % call("GetId", None, "(s)"))
    for name in sorted(call("ListNames", None, "(as)")):
        if not name.startswith(":"):
            continue
        try:
            pid = call("GetConnectionUnixProcessID", GLib.Variant("(s)", (name,)), "(u)")
        except GLib.Error:
            continue
        try:
            exe = os.readlink("/proc/%d/exe" % pid)
        except OSError:
            exe = "-"
        print("conn %s %d %s" % (name, pid, exe))
    return 0


def links(binary):
    """Print the PipeWire nodes of `binary`'s processes and the links into them."""
    try:
        dump = json.loads(subprocess.check_output(["pw-dump"]))
    except (OSError, subprocess.CalledProcessError, ValueError) as e:
        fail("links: pw-dump: %s" % e)

    def props(obj):
        """The properties of a dumped object."""
        return obj.get("info", {}).get("props", {})

    # A node names its process itself or through the client that made it.
    clients = {obj["id"]: props(obj).get("application.process.binary")
               for obj in dump if obj.get("type") == "PipeWire:Interface:Client"}
    owners = {}
    for obj in dump:
        if obj.get("type") != "PipeWire:Interface:Node":
            continue
        p = props(obj)
        owners[obj["id"]] = p.get("application.process.binary") or clients.get(p.get("client.id"))
        if owners[obj["id"]] == binary:
            print("node %d %s %s" % (obj["id"], p.get("media.class", "-"),
                                     p.get("node.name", "-")))
    for obj in dump:
        if obj.get("type") != "PipeWire:Interface:Link":
            continue
        info = obj.get("info", {})
        if owners.get(info.get("input-node-id")) == binary:
            out = info.get("output-node-id")
            print("link %s %s %d %s" % (out, owners.get(out) or "-", info["input-node-id"],
                                        info.get("state", "-")))
    return 0


def main(argv):
    """Serve the command line the module's text gives."""
    verb, args = (argv[1], argv[2:]) if len(argv) > 1 else ("", [])
    if verb == "run" and len(args) >= 2:
        run(args[0], args[1:])
    if verb == "keys" and len(args) >= 2:
        keys(args[0], args[1:])
        return 0
    if verb == "toplevels" and not args:
        toplevels()
        return 0
    if verb == "pattern" and len(args) == 1:
        return pattern(args[0])
    if verb == "differ" and len(args) == 2:
        return differ(args[0], args[1])
    if verb == "rms" and len(args) == 1:
        return rms(args[0])
    if verb == "bus" and len(args) == 1:
        return bus(args[0])
    if verb == "links" and len(args) == 1:
        return links(args[0])
    sys.stderr.write(__doc__.split("\n\n")[1] + "\n")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
