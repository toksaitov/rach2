#!/usr/bin/python3
# The reads and the input of checks.sh, the combined trial's checks on the
# LENOVO, that its shell and deskprobe.py have no command for.
"""Read and drive the trial's desktop for checks.sh.

    probe.py keyboard
    probe.py workspaces
    probe.py changed A.ppm B.ppm
    probe.py tap NODE
    probe.py keys NODE WORD...
    probe.py type NODE
    probe.py mp3 FILE
    probe.py set PROGRAM EDIT...

keyboard    as a client of the session's compositor, print `repeat RATE
            DELAY` from the keyboard's repeat_info and `layouts A|B|...`, the
            layouts that the symbols of the keymap it sends name
workspaces  print `workspaces A|B|...`, the names of the workspaces that the
            compositor lists through ext-workspace-v1, in its order
changed     print `changed F`, the share of the pixels of two binary PPM
            pictures of one size that differ by more than 24 in a channel
tap         write one finger's tap, down and up within 50 ms, to the
            touchpad's event device NODE, at the middle of its surface
keys        deskprobe.py's keys, with F4 among the keys' names
type        type the line on standard input, letters and digits, and Enter on
            the keyboard's event device NODE, so that it is on no command line
mp3         write FILE, a second of silence as MPEG-1 Layer III with an ID3v2
            title, which taglib reads as audio
set         change the labwc settings that the dialogs of PROGRAM,
            nix/desktop/labwc-settings/labwc-settings.py, change, by its own
            code, and have labwc read them, as each dialog does; it runs under
            that program's Python. An EDIT is `rc:A/B=VALUE`, `pointer:
            CATEGORY/KEY=VALUE`, `env:KEY=VALUE`, `buttons:SIDE`, which keeps
            the window's icon, Minimize and Maximize, or `workspaces:A,B,...`

keyboard, workspaces and set run as the session's user with its environment,
tap and type as root. Each uses Python's standard library alone, but set.
"""
import array
import importlib.util
import os
import re
import socket
import struct
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import deskprobe  # noqa: E402

fail = deskprobe.fail
deskprobe.KEYS["f4"] = 62
wl_string, wl_text = deskprobe.wl_string, deskprobe.wl_text


class Client:
    """A Wayland connection that also takes the descriptors events carry."""

    def __init__(self):
        runtime = os.environ.get("XDG_RUNTIME_DIR")
        display = os.environ.get("WAYLAND_DISPLAY")
        if not runtime or not display:
            fail("no XDG_RUNTIME_DIR or WAYLAND_DISPLAY in the environment")
        path = display if display.startswith("/") else os.path.join(runtime, display)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.sock.connect(path)
        except OSError as e:
            fail("%s: %s" % (path, e.strerror))
        self.buf, self.fds, self.next_id = b"", [], 2
        self.globals = {}
        self.registry = self.new_id()
        self.send(1, 1, struct.pack("<I", self.registry))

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
                    fail("an event of %d bytes" % size)
                if len(self.buf) >= size:
                    body, self.buf = self.buf[8:size], self.buf[size:]
                    return obj, opcode, body
            data, extra, _flags, _addr = self.sock.recvmsg(65536, socket.CMSG_SPACE(16 * 4))
            for level, kind, raw in extra:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    self.fds += array.array("i", raw[:len(raw) - len(raw) % 4])
            if not data:
                fail("the compositor closed the connection")
            self.buf += data

    def bind(self, interface, most):
        """Bind the global `interface` at its version or `most`; give its id."""
        if interface not in self.globals:
            fail("the compositor has no %s" % interface)
        name, version = self.globals[interface]
        obj = self.new_id()
        self.send(self.registry, 0, struct.pack("<I", name) + wl_string(interface)
                  + struct.pack("<II", min(version, most), obj))
        return obj

    def roundtrip(self, handle=None):
        """Sync with the compositor, giving `handle` every other event."""
        callback = self.new_id()
        self.send(1, 0, struct.pack("<I", callback))
        while True:
            obj, opcode, body = self.event()
            if obj == callback:
                return
            if obj == 1 and opcode == 0:
                _, code = struct.unpack_from("<II", body)
                fail("protocol error %d: %s" % (code, wl_text(body, 8)[0]))
            elif obj == self.registry and opcode == 0:
                (name,) = struct.unpack_from("<I", body)
                interface, at = wl_text(body, 4)
                (version,) = struct.unpack_from("<I", body, at)
                self.globals[interface] = (name, version)
            elif handle and obj != 1:
                handle(obj, opcode, body)


def keyboard():
    """Print the repeat and the layouts that labwc gives a new keyboard."""
    c = Client()
    c.roundtrip()
    seat = c.bind("wl_seat", 5)
    kbd = c.new_id()
    c.send(seat, 1, struct.pack("<I", kbd))
    got = {}

    def handle(obj, opcode, body):
        if obj == kbd and opcode == 0:
            got["keymap"] = (c.fds.pop(0), struct.unpack_from("<II", body)[1])
        elif obj == kbd and opcode == 5:
            got["repeat"] = struct.unpack_from("<ii", body)

    c.roundtrip(handle)
    c.roundtrip(handle)
    if "repeat" not in got or "keymap" not in got:
        fail("no %s from the compositor" % " or ".join(k for k in ("keymap", "repeat") if k not in got))
    fd, size = got["keymap"]
    text = os.pread(fd, size, 0).decode("utf-8", "replace")
    print("repeat %d %d" % got["repeat"])
    print("layouts %s" % "|".join(layouts_of(text)))


def layouts_of(text):
    """Give the layouts that a keymap's symbols name, as the panel's mark reads
    them in nix/desktop/keyboard.c: pc_us_de_2_inet(evdev) is us, then de."""
    header = re.search(r'xkb_symbols "([^"]*)"', text)
    if not header:
        return []
    words, word, depth = [], "", 0
    for ch in header.group(1) + "\0":
        if ch == "\0" or (depth == 0 and ch in "_+:"):
            words.append(word)
            word = ""
            continue
        depth += (ch == "(") - (ch == ")")
        word += ch
    if len(words) < 2 or words[0] != "pc":
        return []
    names, i, group = [words[1]], 2, 2
    while i + 1 < len(words) and words[i + 1] == str(group):
        names.append(words[i])
        i, group = i + 2, group + 1
    return [n.split("(")[0] for n in names]


def workspaces():
    """Print the workspaces that labwc lists, in its order."""
    c = Client()
    c.roundtrip()
    manager = c.bind("ext_workspace_manager_v1", 1)
    names, done = {}, []

    def handle(obj, opcode, body):
        if obj == manager and opcode == 1:
            names[struct.unpack_from("<I", body)[0]] = ""
        elif obj == manager and opcode == 2:
            done.append(True)
        elif obj in names and opcode == 1:
            names[obj] = wl_text(body)[0]
        elif obj in names and opcode == 5:
            del names[obj]

    for _ in range(5):
        c.roundtrip(handle)
        if done:
            break
    if not done:
        fail("no done from ext_workspace_manager_v1")
    print("workspaces %s" % "|".join(names.values()))


def ppm(path):
    """Give the width, the height and the bytes of a binary PPM picture."""
    with open(path, "rb") as f:
        data = f.read()
    fields = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", data)
    if not fields:
        fail("%s: not a binary PPM" % path)
    return int(fields.group(1)), int(fields.group(2)), data[fields.end():]


def changed(a, b):
    """Print the share of the pixels that differ between two pictures."""
    wa, ha, pa = ppm(a)
    wb, hb, pb = ppm(b)
    if (wa, ha) != (wb, hb):
        fail("%s is %dx%d and %s %dx%d" % (a, wa, ha, b, wb, hb))
    n = wa * ha
    differ = sum(1 for i in range(0, 3 * n, 3)
                 if max(abs(pa[i] - pb[i]), abs(pa[i + 1] - pb[i + 1]), abs(pa[i + 2] - pb[i + 2])) > 24)
    print("changed %.3f" % (differ / n))


# Linux's event types and codes (include/uapi/linux/input-event-codes.h).
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
BTN_TOOL_FINGER, BTN_TOUCH = 0x145, 0x14a
ABS_X, ABS_Y, ABS_PRESSURE = 0x00, 0x01, 0x18
ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y = 0x2f, 0x35, 0x36
ABS_MT_TRACKING_ID, ABS_MT_PRESSURE = 0x39, 0x3a


def tap(node):
    """Tap the middle of the touchpad `node` once with one finger."""
    import fcntl
    fd = os.open(node, os.O_RDWR)
    bits = bytearray(8)
    # EVIOCGBIT(EV_ABS, 8) and EVIOCGABS(axis), struct input_absinfo.
    fcntl.ioctl(fd, 0x80084523, bits)
    has = lambda axis: bits[axis // 8] >> (axis % 8) & 1  # noqa: E731

    def middle(axis):
        info = bytearray(24)
        fcntl.ioctl(fd, 0x80184540 + axis, info)
        _value, low, high = struct.unpack_from("<iii", info)
        return low, high, (low + high) // 2

    x, y = middle(ABS_X)[2], middle(ABS_Y)[2]
    down = [(EV_ABS, ABS_MT_SLOT, 0), (EV_ABS, ABS_MT_TRACKING_ID, 4242),
            (EV_ABS, ABS_MT_POSITION_X, x), (EV_ABS, ABS_MT_POSITION_Y, y)]
    up = [(EV_ABS, ABS_MT_SLOT, 0), (EV_ABS, ABS_MT_TRACKING_ID, -1)]
    # A pressure below libinput's threshold is no touch, and one far above it
    # a palm's: a third of the axis is a finger's.
    for axis in (ABS_PRESSURE, ABS_MT_PRESSURE):
        if has(axis):
            low, high, _ = middle(axis)
            down.append((EV_ABS, axis, low + (high - low) // 3))
            up.append((EV_ABS, axis, low))
    down += [(EV_KEY, BTN_TOUCH, 1), (EV_KEY, BTN_TOOL_FINGER, 1),
             (EV_ABS, ABS_X, x), (EV_ABS, ABS_Y, y), (EV_SYN, 0, 0)]
    up += [(EV_KEY, BTN_TOUCH, 0), (EV_KEY, BTN_TOOL_FINGER, 0), (EV_SYN, 0, 0)]
    try:
        os.write(fd, b"".join(deskprobe.EVENT.pack(0, 0, *e) for e in down))
        time.sleep(0.05)
        os.write(fd, b"".join(deskprobe.EVENT.pack(0, 0, *e) for e in up))
    except OSError as e:
        fail("tap: %s: %s" % (node, e.strerror))
    finally:
        os.close(fd)


def type_line(node):
    """Type the line on standard input and Enter."""
    line = sys.stdin.readline().rstrip("\n")
    if not re.fullmatch(r"[A-Za-z0-9]*", line):
        fail("type: only letters and digits are typed")
    deskprobe.keys(node, ["text:" + line, "enter"])


def mp3(path):
    """Write a second of silence as an MP3 with the title Combined trial."""
    title = b"\0Combined trial"
    frame = b"TIT2" + struct.pack(">IH", len(title), 0) + title
    size = len(frame)
    syncsafe = bytes((size >> s) & 0x7f for s in (21, 14, 7, 0))
    # MPEG-1 Layer III, 128 kbit/s, 44.1 kHz, mono, no CRC: 417 bytes a
    # frame, whose side information and data are zero, which decode as
    # silence.
    audio = (b"\xff\xfb\x90\xc0" + bytes(413)) * 38
    with open(path, "wb") as f:
        f.write(b"ID3\x03\x00\x00" + syncsafe + frame + audio)


def settings(program, edits):
    """Change labwc's settings by the dialogs' own code, and reconfigure."""
    spec = importlib.util.spec_from_file_location("labwc_settings", program)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    rc, env = None, None
    for edit in edits:
        kind, _, rest = edit.partition(":")
        key, _, value = rest.partition("=")
        if kind in ("rc", "pointer", "buttons", "workspaces") and rc is None:
            rc = m.Rc()
        if kind == "rc":
            rc.set(tuple(key.split("/")), value)
        elif kind == "pointer":
            category, _, name = key.partition("/")
            rc.set_pointer(category, name, value)
        elif kind == "buttons":
            rc.set(("theme", "titlebar", "layout"), m.make_layout(key, True, {"iconify", "max"}))
        elif kind == "workspaces":
            # The edit of the dialog's save_workspaces.
            names = key.split(",")
            for d in m.kids(rc.root, "desktops"):
                for group in m.kids(d, "names"):
                    rc.remove(group)
            rc.set(("desktops", "number"), str(len(names)))
            group = rc.element(rc.container(("desktops",)), "names")
            for name in names:
                rc.element(group, "name").text = name
        elif kind == "env":
            env = env or m.Environment()
            env.set(key, value)
        else:
            fail("set: %s: no such edit" % edit)
    if rc is not None:
        rc.save()
    if env is not None:
        env.save()
    if not m.reconfigure():
        fail("set: labwc was not asked to reconfigure: LABWC_PID=%s" % os.environ.get("LABWC_PID"))


def main(argv):
    """Serve the command line the module's text gives."""
    verb, args = (argv[1], argv[2:]) if len(argv) > 1 else ("", [])
    if verb == "keyboard" and not args:
        keyboard()
    elif verb == "workspaces" and not args:
        workspaces()
    elif verb == "changed" and len(args) == 2:
        changed(*args)
    elif verb == "tap" and len(args) == 1:
        tap(args[0])
    elif verb == "keys" and len(args) >= 2:
        deskprobe.keys(args[0], args[1:])
    elif verb == "type" and len(args) == 1:
        type_line(args[0])
    elif verb == "mp3" and len(args) == 1:
        mp3(args[0])
    elif verb == "set" and len(args) >= 2:
        settings(args[0], args[1:])
    else:
        sys.stderr.write(__doc__.split("\n\n")[1] + "\n")
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
