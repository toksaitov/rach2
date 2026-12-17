#!/usr/bin/python3
"""Record the screen and a tone with OBS Studio in a desktop session for
obs_scenario, and judge the recording on the host.

  obs.py run SESSION
      as root in the guest: the rows of the obs case of SESSION, xfce or
      sway, in their order: session, menu, setup, record, restore
  obs.py here [WARMUP]
      as the user of a running Wayland session, in its environment, on a
      Linux reference such as obs-debian.sh's Debian guest: the rows here,
      start, setup, record and restore, with OBS started by the probe in
      place of the menu, and WARMUP seconds (WARMUP_SECONDS) recorded and
      removed before the recording kept; 0 keeps the session's first
  obs.py judge FILE WIDTH HEIGHT FRAMES STEPS
      on the host: the rows tracks, marks, steps and tone of the recording
      FILE, whose screen was WIDTH by HEIGHT, holding at least FRAMES frames
      with the pattern's step read and STEPS distinct steps

For each row it prints `obs: result: ROW: ...` when the row held or `obs:
failed: ROW: ...` when it did not, and then `obs: done: ROW`; it exits 0 when
every row held. A guest row that fails ends the rows after it but restore,
which always runs. The `menu` row prints `obs: ready: menu` when the
scenario must open the session's menu, type OBS's name and press Return
through QMP, as a person at the machine does.

The guest rows write portal-wlr's configuration, with its chooser off, and
OBS's configuration in the desktop user's home, and put back what they found
there on every exit, from handlers installed before the first write. OBS's
own WebSocket server on loopback, which its configuration enables without a
password, takes the profile's video and output settings, the screen's source
and Desktop Audio in the launch the menu started. The pattern client of
tests/graphics/screencast/ draws full screen with its position marks while
OBS records and paplay plays a tone into the default sink.

The judge decodes the file with the host's ffprobe and ffmpeg and reads
each frame's luma at the places pattern.h's position marks and bar have:
the layout and the thresholds below are pattern.h's, which has the
reasons.
"""
import base64
import hashlib
import json
import math
import mmap
import os
from pathlib import Path
import pwd
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback

UID = 1001
USER = "desktop"
HOME = Path("/home/desktop")
RUNTIME = Path("/run/user/%d" % UID)
WORK = Path("/tmp/obs-probe")
SAVED = WORK / "saved"
RECORDINGS = Path("/tmp/obs-rec")
RECORDING = WORK / "recording.mkv"
CONFIG = HOME / ".config"
PORTAL = CONFIG / "xdg-desktop-portal-wlr"
OBSDIR = CONFIG / "obs-studio"
SCREENCAST = WORK / "screencast"
PORT = 4455
VERSION = "30.2.3"
APP_IDS = ("com.obsproject.Studio", "obs")

# The captures in a row, each half a second after the last, that must be the
# same before the screen counts as settled. Two captures are the same when at
# most SAME_ROWS rows differ, as a panel's clock does, which Sway's bar
# redraws every second; the menu has shown when more than MENU_ROWS rows
# differ from the settled screen. The screen the menu's key waits for also
# shows the desktop's background, xfdesktop's backdrop or swaybg's wallpaper,
# in its bottom-right corner, which no panel or icon covers: until a slow
# guest has drawn it, the corner is black, as the compositor leaves what no
# client covers, and its arrival changes more than MENU_ROWS rows, as the
# menu does. In Xfce it shows the panel, the dock and the first icon too,
# whose arrival changes as many rows and takes the keyboard from a menu
# opened before it (desktops_scenario.c, settle). The panel and the dock are
# each a bar of one colour through at least one BAR_PART of the first and the
# last row; the icon gives at least ICON_PIXELS pixels with more blue than
# red to the columns left of a tenth of the width, in the rows from a 25th to
# a quarter of the height, where the wallpaper has none.
SETTLE_CAPTURES = 3
SAME_ROWS = 32
MENU_ROWS = 64
BAR_PART = 8
ICON_COLUMNS, ICON_TOP, ICON_BOTTOM = 10, 25, 4
ICON_PIXELS = 500

# The ids of OBS's PipeWire screen source, the newer first.
SCREEN_KINDS = ("pipewire-screen-capture-source", "pipewire-desktop-capture-source")

# The recording and the tone.
SECONDS = 10
FPS = 30
# The recording made and removed before the one judged. OBS gives each
# DMA-BUF of its screen source back to PipeWire before its graphics thread
# draws it. The first recording of OBS's session holds that thread longest,
# its longest conversion of a frame taking 13 to 76 ms against a median of
# 0.03 ms; while OBS's PipeWire thread waits for the graphics thread,
# portal-wlr refills the buffer given back, and the file shows a newer
# picture before an older one, in Debian's guest as in Rach2's
# (dev-log/91-obs/upstream.md, "OBS draws a screen cast's DMA-BUF after
# giving it back to PipeWire").
WARMUP_SECONDS = 2
TONE_HZ = 1000
TONE_DBFS = -12.0
TONE_SECONDS = 8
RATE = 48000
# The tone's frequency and level as the judge allows them, and the seconds
# of the recording that must hold it.
TONE_HZ_SLACK = 10
TONE_DB_SLACK = 6.0
TONE_LEAST = 7

# pattern.h's layout of the position marks and the step's bar.
MARK_CELL, MARK_GRID, MARK_INSET, MARK_BORDER = 32, 3, 32, 16
MARK_SIZE = MARK_CELL * MARK_GRID
BAR_BITS, BAR_CELL = 16, 24
BAR_WIDTH = BAR_BITS * BAR_CELL
MARK_MIN_W = 2 * (MARK_INSET + MARK_SIZE + 2 * MARK_BORDER) + BAR_WIDTH
MARK_MIN_H = 3 * MARK_SIZE + 4 * MARK_BORDER + 2 * MARK_INSET
WHITE, BLACK, BIT_GAP = 168, 88, 64
MARK_CODES = (483, 125, 169, 83, 166)
MARK_NAMES = ("top left", "top right", "bottom left", "bottom right", "centre")


class Failed(Exception):
    """A row that did not hold, with the reason."""


def say(text):
    """Print `text` as a line of the probe's output at once."""
    print(text, flush=True)


def pause(seconds):
    """Yield between two observations of a state another process changes."""
    time.sleep(seconds)


# ---------------------------------------------------------------------------
# The processes and the session, as tests/graphics/desktops.py has them.


def procs():
    """Give each process as a dict of pid, ppid, uid, comm, argv and state."""
    found = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            stat = (entry / "stat").read_text()
            status = (entry / "status").read_text()
            cmdline = (entry / "cmdline").read_bytes()
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
        comm = stat[stat.index("(") + 1:stat.rindex(")")]
        fields = stat[stat.rindex(")") + 2:].split()
        uid = next((line.split()[1] for line in status.splitlines() if line.startswith("Uid:")), "-1")
        argv = [a.decode(errors="replace") for a in cmdline.split(b"\0") if a]
        found.append({"pid": int(entry.name), "ppid": int(fields[1]), "uid": int(uid),
                      "comm": comm, "argv": argv, "state": fields[0]})
    return found


def alive(pid):
    """Give whether process `pid` runs and has not exited."""
    try:
        stat = Path("/proc/%d/stat" % pid).read_text()
    except (FileNotFoundError, ProcessLookupError):
        return False
    return stat[stat.rindex(")") + 2] != "Z"


def ancestry(pid):
    """Give `pid` and its ancestors, nearest first, as (pid, program name)."""
    table = {p["pid"]: p for p in procs()}
    chain = []
    while pid in table and pid > 1 and len(chain) < 32:
        p = table[pid]
        chain.append((pid, os.path.basename(p["argv"][0]) if p["argv"] else p["comm"]))
        pid = p["ppid"]
    return chain


def environ(pid):
    """Give the environment of `pid` as a dict, or {} once it has gone."""
    try:
        data = Path("/proc/%d/environ" % pid).read_bytes()
    except (FileNotFoundError, ProcessLookupError):
        return {}
    return dict(item.decode(errors="replace").partition("=")[::2] for item in data.split(b"\0") if item)


def desktopctl(*words):
    """Run desktopctl as root and give its reply; a refusal fails the row."""
    run = subprocess.run(["desktopctl", *words], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, check=False)
    if run.returncode != 0:
        raise Failed("desktopctl %s: status %d: %s" % (" ".join(words), run.returncode,
                                                      run.stdout.strip()))
    return run.stdout


def current():
    """Give the supervisor's state, the fields of /run/rach2-desktop/current,
    or an empty dictionary before the supervisor has written it."""
    try:
        text = Path("/run/rach2-desktop/current").read_text()
    except OSError:
        return {}
    return dict(line.partition(" ")[::2] for line in text.splitlines())


def session_start(name):
    """Have the supervisor run session `name` and give its generation. The
    control socket exists once the supervisor has written its state; a boot
    that starts `name` by default has it starting or serving already, and
    any other state gets `choose` and `start`, which leave the saved choice
    as it was."""
    while not current():
        pause(0.2)
    # A start runs the login window unless root has named an automatic login.
    desktopctl("autologin", USER)
    state = current()
    if state.get("session") == name and state.get("state") in ("starting", "serving"):
        return state["generation"]
    desktopctl("choose", name)
    gen = re.search(r"^accepted (\d+)$", desktopctl("start"), re.M)
    if not gen:
        raise Failed("desktopctl start of %s gave no generation" % name)
    return gen.group(1)


def socket_of(pid):
    """Give the name of the Wayland socket in the runtime directory whose
    server is `pid`."""
    while True:
        for entry in sorted(RUNTIME.glob("wayland-*")):
            if entry.name.endswith(".lock"):
                continue
            with socket.socket(socket.AF_UNIX) as s:
                try:
                    s.connect(str(entry))
                    peer = struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED,
                                                            struct.calcsize("3i")))[0]
                except OSError:
                    continue
            if peer == pid:
                return entry.name
        if not alive(pid):
            raise Failed("the compositor %d ended before it served a socket" % pid)
        pause(0.2)


def bus_of(pid):
    """Give the session bus address of the compositor `pid`'s session, from
    its environment or from the nearest process of uid 1001 that has one."""
    address = environ(pid).get("DBUS_SESSION_BUS_ADDRESS")
    while not address:
        for p in sorted(procs(), key=lambda p: p["pid"]):
            if p["uid"] == UID and p["pid"] >= pid:
                address = environ(p["pid"]).get("DBUS_SESSION_BUS_ADDRESS")
                if address:
                    break
        else:
            if not alive(pid):
                raise Failed("the compositor %d ended before its session had a bus" % pid)
            pause(0.2)
    return address


def take_user():
    """Make the user who runs the probe the desktop user: its uid, name, home
    and runtime directory, for `here` on a Linux reference, whose session
    belongs to the user who logged in."""
    global UID, USER, HOME, RUNTIME, CONFIG, PORTAL, OBSDIR  # pylint: disable=global-statement
    entry = pwd.getpwuid(os.getuid())
    UID, USER, HOME = entry.pw_uid, entry.pw_name, Path(entry.pw_dir)
    RUNTIME = Path(os.environ.get("XDG_RUNTIME_DIR") or "/run/user/%d" % UID)
    CONFIG = HOME / ".config"
    PORTAL = CONFIG / "xdg-desktop-portal-wlr"
    OBSDIR = CONFIG / "obs-studio"


def session_env(state):
    """Give the environment a program of the desktop user's session has: the
    session's own when the probe runs in it."""
    if "env" in state:
        return dict(state["env"])
    return {"HOME": str(HOME), "USER": USER, "LOGNAME": USER, "PATH": "/usr/local/bin:/usr/bin:/bin",
            "XDG_RUNTIME_DIR": str(RUNTIME), "WAYLAND_DISPLAY": state["wayland"],
            "DBUS_SESSION_BUS_ADDRESS": state["bus"], "LANG": "C.UTF-8"}


def identity():
    """Give the keywords of subprocess that run a program as the desktop
    user: none when the probe is that user, who may not set its groups."""
    if os.getuid() == UID:
        return {}
    return {"user": UID, "group": UID, "extra_groups": os.getgrouplist(USER, UID)}


def as_user(argv, state, **kw):
    """Run `argv` as the desktop user in the session's environment and give
    the finished process, its output text."""
    return subprocess.run(argv, env=session_env(state), **identity(), cwd=str(HOME),
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, errors="replace", check=False, **kw)


def user_start(argv, state, log):
    """Start `argv` as the desktop user in the session's environment, in a
    process group of its own, its output into the file `log`."""
    with open(log, "w") as out:
        return subprocess.Popen(argv, env=session_env(state), **identity(), cwd=str(HOME),
                                stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                start_new_session=True)


# ---------------------------------------------------------------------------
# Wayland: a few requests and events of the core protocol and of
# wlr-foreign-toplevel-management, by their numbers.


def wl_string(text):
    """Encode `text` as a Wayland string: length, bytes, NUL, padding."""
    data = text.encode() + b"\0"
    return struct.pack("=I", len(data)) + data + b"\0" * (-len(data) % 4)


def wl_take_string(body, at=0):
    """Decode the Wayland string at `at` of `body`; give it and the offset
    past it."""
    length = struct.unpack_from("=I", body, at)[0]
    text = body[at + 4:at + 4 + max(length - 1, 0)].decode(errors="replace")
    return text, at + 4 + length + (-length % 4)


class Wayland:
    """A connection to a compositor, its objects' handlers and globals."""

    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.last = 1
        self.buf = b""
        self.handlers = {}
        self.globals = {}
        self.registry = self.new()
        self.handlers[self.registry] = self.on_registry
        self.send(1, 1, struct.pack("=I", self.registry))  # wl_display.get_registry
        self.roundtrip()

    def new(self):
        """Give the next client object id."""
        self.last += 1
        return self.last

    def send(self, obj, opcode, body=b"", fds=()):
        """Send request `opcode` of object `obj` with `body`, and the file
        descriptors `fds` beside it."""
        data = struct.pack("=II", obj, (8 + len(body)) << 16 | opcode) + body
        if fds:
            socket.send_fds(self.sock, [data], list(fds))
        else:
            self.sock.sendall(data)

    def on_registry(self, opcode, body):
        """Note each global the registry announces."""
        if opcode == 0:
            name = struct.unpack_from("=I", body)[0]
            interface, at = wl_take_string(body, 4)
            self.globals.setdefault(interface, []).append((name, struct.unpack_from("=I", body, at)[0]))

    def bind(self, interface, version):
        """Bind the first global `interface` at `version` or its own lower one."""
        if interface not in self.globals:
            raise Failed("the compositor offers no %s" % interface)
        name, offered = self.globals[interface][0]
        obj = self.new()
        self.send(self.registry, 0, struct.pack("=I", name) + wl_string(interface) +
                  struct.pack("=II", min(version, offered), obj))
        return obj

    def dispatch(self):
        """Read once from the compositor and run the handlers of its events."""
        data = self.sock.recv(1 << 16)
        if not data:
            raise Failed("the compositor closed the connection")
        self.buf += data
        while len(self.buf) >= 8:
            obj, word = struct.unpack_from("=II", self.buf)
            size, opcode = word >> 16, word & 0xffff
            if len(self.buf) < size:
                break
            body, self.buf = self.buf[8:size], self.buf[size:]
            if obj == 1 and opcode == 0:
                code = struct.unpack_from("=II", body)
                raise Failed("Wayland error %d on object %d: %s" %
                             (code[1], code[0], wl_take_string(body, 8)[0]))
            if obj in self.handlers:
                self.handlers[obj](opcode, body)

    def roundtrip(self):
        """Wait until the compositor has answered every request sent."""
        done = []
        callback = self.new()
        self.handlers[callback] = lambda opcode, body: done.append(1)
        self.send(1, 0, struct.pack("=I", callback))  # wl_display.sync
        while not done:
            self.dispatch()
        del self.handlers[callback]

    def close(self):
        """Close the connection."""
        self.sock.close()


def output_size(socket_name):
    """Give the current mode of the session's first output as (W, H)."""
    wl = Wayland(str(RUNTIME / socket_name))
    output = wl.bind("wl_output", 2)
    modes = []

    def on_output(opcode, body):
        if opcode == 1:  # mode: flags, width, height, refresh
            flags, width, height, _ = struct.unpack_from("=Iiii", body)
            if flags & 1:  # current
                modes.append((width, height))

    wl.handlers[output] = on_output
    wl.roundtrip()
    wl.close()
    if not modes:
        raise Failed("the output reported no current mode")
    return modes[-1]


def screen_rows(socket_name):
    """Capture the session's first output through wlr-screencopy into shared
    memory and give a digest of each row of its pixels, whether the
    bottom-right pixel is black, and whether the picture shows Xfce's panel,
    dock and first icon. QEMU's screendump has no surface while
    virgl scans out a GL resource, so the menu's waits read the screen here,
    as the compositor composes it. The output's formats have 32 bits a
    pixel, the alpha or padding in the top byte, so black has the other
    three bytes zero."""
    wl = Wayland(str(RUNTIME / socket_name))
    try:
        shm = wl.bind("wl_shm", 1)
        output = wl.bind("wl_output", 1)
        manager = wl.bind("zwlr_screencopy_manager_v1", 3)
        version = min(3, wl.globals["zwlr_screencopy_manager_v1"][0][1])
        frame = wl.new()
        shape = []
        state = {}

        def on_frame(opcode, body):
            if opcode == 0:  # buffer: format, width, height, stride
                shape.append(struct.unpack_from("=IIII", body))
            elif opcode == 1:  # flags: 1 for rows from the bottom up
                state["flags"] = struct.unpack_from("=I", body)[0]
            elif opcode == 2:
                state["ready"] = True
            elif opcode == 3:
                state["failed"] = True
            elif opcode == 6:  # buffer_done
                state["described"] = True

        wl.handlers[shm] = lambda opcode, body: None
        wl.handlers[frame] = on_frame
        wl.send(manager, 0, struct.pack("=IiI", frame, 0, output))  # capture_output
        while not shape or (version >= 3 and "described" not in state):
            if "failed" in state:
                raise Failed("the compositor refused to capture the output")
            wl.dispatch()
        fmt, width, height, stride = shape[0]
        size = stride * height
        fd = os.memfd_create("obs-screen")
        try:
            os.ftruncate(fd, size)
            pool, buffer = wl.new(), wl.new()
            wl.send(shm, 0, struct.pack("=Ii", pool, size), fds=(fd,))  # create_pool
            wl.send(pool, 0, struct.pack("=IiiiiI", buffer, 0, width, height, stride, fmt))
            wl.send(frame, 0, struct.pack("=I", buffer))  # copy
            while "ready" not in state:
                if "failed" in state:
                    raise Failed("the compositor failed to copy the output")
                wl.dispatch()
            with mmap.mmap(fd, size, prot=mmap.PROT_READ) as pixels:
                rows = [pixels[y * stride:(y + 1) * stride] for y in range(height)]
                shown = rows[::-1] if state.get("flags", 0) & 1 else rows
                # wl_shm's formats 0 and 1, ARGB8888 and XRGB8888, have blue in
                # the lowest byte; ABGR8888 and XBGR8888 have red there.
                return ([hashlib.blake2b(row, digest_size=8).digest() for row in rows],
                        shown[-1][(width - 1) * 4:(width - 1) * 4 + 3] == b"\0\0\0",
                        panel_shown(shown, width, 0 if fmt in (0, 1) else 2))
        finally:
            os.close(fd)
    finally:
        wl.close()


def bar(row, width):
    """Give whether a run of one colour through the middle of `row`, of
    `width` pixels of 32 bits, fills at least one BAR_PART of it and not the
    whole of it."""
    colours = [row[x * 4:x * 4 + 3] for x in range(width)]
    middle = colours[width // 2]
    left = right = width // 2
    while left > 0 and colours[left - 1] == middle:
        left -= 1
    while right < width and colours[right] == middle:
        right += 1
    return width // BAR_PART <= right - left < width


def panel_shown(rows, width, blue):
    """Give whether `rows`, a picture from its top row down whose pixels have
    their blue in byte `blue`, show Xfce's panel, its dock and its first
    icon."""
    red = 2 - blue
    icon = sum(row[x + blue] > row[x + red]
               for row in rows[len(rows) // ICON_TOP:len(rows) // ICON_BOTTOM]
               for x in range(0, width // ICON_COLUMNS * 4, 4))
    return bar(rows[0], width) and bar(rows[-1], width) and icon >= ICON_PIXELS


def differ(a, b):
    """Give the number of rows in which two captures differ, all of them
    when their sizes differ."""
    if len(a) != len(b):
        return max(len(a), len(b))
    return sum(x != y for x, y in zip(a, b))


def toplevel(socket_name, pid):
    """Wait for a toplevel whose app_id is one of APP_IDS, while the process
    `pid` runs, and give its app_id and title."""
    wl = Wayland(str(RUNTIME / socket_name))
    manager = wl.bind("zwlr_foreign_toplevel_manager_v1", 3)
    seen = {}

    def handle(obj):
        pending = {}

        def event(opcode, body):
            if opcode == 0:
                pending["title"] = wl_take_string(body)[0]
            elif opcode == 1:
                pending["app_id"] = wl_take_string(body)[0]
            elif opcode == 5:  # done
                seen[obj] = dict(seen.get(obj, {}), **pending)
            elif opcode == 6:  # closed
                seen.pop(obj, None)
        return event

    def on_manager(opcode, body):
        if opcode == 0:  # toplevel
            obj = struct.unpack_from("=I", body)[0]
            wl.handlers[obj] = handle(obj)

    wl.handlers[manager] = on_manager
    shown = None
    while True:
        wl.roundtrip()
        found = [t for t in seen.values() if t.get("app_id") in APP_IDS]
        if found:
            wl.close()
            return found[0]["app_id"], found[0].get("title", "")
        names = sorted(t.get("app_id", "-") for t in seen.values())
        if names != shown:
            say("obs: toplevels: %s" % (", ".join(names) or "none"))
            shown = names
        if pid is not None and not alive(pid):
            raise Failed("OBS, pid %d, ended before it mapped its window" % pid)
        pause(0.2)


# ---------------------------------------------------------------------------
# obs-websocket 5 over a WebSocket of RFC 6455, unmasked from the server and
# masked from the client, text frames alone.


class Socket:
    """A connection to OBS's WebSocket server, identified with no events."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port))
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall(("GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
                           "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Protocol: obswebsocket.json\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n" % (port, key)).encode())
        head = b""
        while b"\r\n\r\n" not in head:
            data = self.sock.recv(4096)
            if not data:
                raise Failed("OBS's WebSocket server closed the handshake")
            head += data
        head, self.buf = head.split(b"\r\n\r\n", 1)
        if not head.startswith(b"HTTP/1.1 101"):
            raise Failed("OBS's WebSocket server answered %s" % head.split(b"\r\n")[0].decode())
        hello = self.receive()
        if hello.get("op") != 0:
            raise Failed("no Hello from OBS: %r" % hello)
        if "authentication" in hello.get("d", {}):
            raise Failed("OBS's WebSocket server asks for a password")
        self.send({"op": 1, "d": {"rpcVersion": 1, "eventSubscriptions": 0}})
        if self.receive().get("op") != 2:
            raise Failed("OBS did not identify the client")
        self.serial = 0

    def send(self, message):
        """Send `message` as JSON in one masked text frame."""
        data = json.dumps(message).encode()
        mask = os.urandom(4)
        if len(data) < 126:
            head = struct.pack("!BB", 0x81, 0x80 | len(data))
        elif len(data) < 1 << 16:
            head = struct.pack("!BBH", 0x81, 0x80 | 126, len(data))
        else:
            head = struct.pack("!BBQ", 0x81, 0x80 | 127, len(data))
        self.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def take(self, n):
        """Give the next `n` bytes the server sent."""
        while len(self.buf) < n:
            data = self.sock.recv(1 << 16)
            if not data:
                raise Failed("OBS closed its WebSocket")
            self.buf += data
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def receive(self):
        """Give the next text message the server sent, decoded."""
        text = b""
        while True:
            first, second = self.take(2)
            length = second & 0x7f
            if length == 126:
                length = struct.unpack("!H", self.take(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self.take(8))[0]
            mask = self.take(4) if second & 0x80 else None
            data = self.take(length)
            if mask:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
            opcode = first & 0x0f
            if opcode == 8:
                raise Failed("OBS closed its WebSocket: %r" % data[2:].decode(errors="replace"))
            if opcode == 9:  # ping
                self.sock.sendall(struct.pack("!BB", 0x8a, 0x80) + b"\0\0\0\0")
                continue
            if opcode in (0, 1):
                text += data
                if first & 0x80:
                    return json.loads(text)

    def request(self, kind, data=None):
        """Send request `kind` with `data` and give its responseData; a
        request OBS refuses fails the row."""
        self.serial += 1
        ident = "%s-%d" % (kind, self.serial)
        message = {"requestType": kind, "requestId": ident}
        if data is not None:
            message["requestData"] = data
        self.send({"op": 6, "d": message})
        while True:
            reply = self.receive()
            if reply.get("op") == 7 and reply["d"].get("requestId") == ident:
                break
        status = reply["d"]["requestStatus"]
        if not status.get("result"):
            raise Failed("OBS refused %s %s: %s %s" % (kind, json.dumps(data or {}), status.get("code"),
                                                      status.get("comment", "")))
        return reply["d"].get("responseData") or {}

    def request_on_graphics(self, kind, data):
        """Send request `kind` with `data` alone in a batch of execution type
        SerialFrame, which OBS runs on its graphics thread, and give its
        responseData; a request OBS refuses fails the row. A screen source
        made on the WebSocket's own thread stays 0x0: its portal session
        waits for a D-Bus reply that the thread's GLib context never
        dispatches, where the graphics thread uses the default context."""
        self.serial += 1
        ident = "batch-%d" % self.serial
        self.send({"op": 8, "d": {"requestId": ident, "haltOnFailure": True, "executionType": 1,
                                  "requests": [{"requestType": kind, "requestId": kind,
                                                "requestData": data}]}})
        while True:
            reply = self.receive()
            if reply.get("op") == 9 and reply["d"].get("requestId") == ident:
                break
        results = reply["d"].get("results") or [{}]
        status = results[0].get("requestStatus") or {}
        if not status.get("result"):
            raise Failed("OBS refused %s %s in a batch: %s %s" % (
                kind, json.dumps(data), status.get("code"), status.get("comment", "")))
        return results[0].get("responseData") or {}

    def close(self):
        """Close the connection."""
        self.sock.close()


def connect(pid):
    """Connect to OBS's WebSocket server once it listens, while OBS, `pid`,
    runs."""
    while True:
        try:
            return Socket(PORT)
        except ConnectionRefusedError:
            if not alive(pid):
                raise Failed("OBS, pid %d, ended before its WebSocket server listened" % pid)
            pause(0.2)


# ---------------------------------------------------------------------------
# The files the case writes in the desktop user's home, and their restore.


def snapshot():
    """Give each file, link and directory under portal-wlr's and OBS's
    configuration with its digest, target or mode, the state restore puts
    back."""
    seen = {}
    for top in (PORTAL, OBSDIR):
        if not top.exists() and not top.is_symlink():
            continue
        for path in [top] + sorted(top.rglob("*")):
            if path.is_symlink():
                seen[str(path)] = "link %s" % os.readlink(path)
            elif path.is_dir():
                seen[str(path)] = "dir %o" % (path.stat().st_mode & 0o7777)
            else:
                seen[str(path)] = "file %s" % hashlib.sha256(path.read_bytes()).hexdigest()
    return seen


class Home:
    """The desktop user's configuration that the case replaces: kept aside
    before the first write and put back by restore."""

    def __init__(self):
        self.before = None
        self.made = []
        self.kept = {}

    def keep(self):
        """Move portal-wlr's and OBS's configuration aside, noting what
        existed, and make the directories the case writes in."""
        self.before = snapshot()
        SAVED.mkdir(parents=True, exist_ok=True)
        for top in (PORTAL, OBSDIR):
            if top.exists() or top.is_symlink():
                aside = SAVED / top.name
                shutil.move(str(top), str(aside))
                self.kept[top] = aside
        for path in (CONFIG, PORTAL, OBSDIR):
            if not path.exists():
                path.mkdir(mode=0o755)
                os.chown(path, UID, UID)
                self.made.append(path)

    def restore(self):
        """Remove what the case wrote and put back what keep moved aside.
        Give the paths that differ from what keep found, none when restore
        put everything back."""
        for top in (PORTAL, OBSDIR):
            if top in self.made or top in self.kept:
                if top.is_dir() and not top.is_symlink():
                    shutil.rmtree(top)
                elif top.exists() or top.is_symlink():
                    top.unlink()
        for top, aside in self.kept.items():
            shutil.move(str(aside), str(top))
        if CONFIG in self.made:
            try:
                CONFIG.rmdir()
            except OSError:
                pass
        if self.before is None:
            return []
        after = snapshot()
        return sorted(p for p in set(self.before) | set(after) if self.before.get(p) != after.get(p))


def write(path, text):
    """Write `text` to `path`, owned by the desktop user."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    os.chown(path, UID, UID)


def chown_tree(top):
    """Give the desktop user the directory `top` and everything under it."""
    for path in [top] + list(top.rglob("*")):
        os.chown(path, UID, UID)


def write_config():
    """Write portal-wlr's configuration, with its chooser off, and OBS's: its
    global settings with no first-run wizard, a profile Rach2 recording in
    Simple mode with x264 into Matroska in RECORDINGS, a scene collection
    Rach2 of one empty scene and Desktop Audio, and obs-websocket on
    loopback without a password."""
    write(PORTAL / "config", "[screencast]\nchooser_type=none\n")
    # LastVersion is VERSION as libobs packs it, so no first-run dialog shows.
    major, minor, patch = (int(n) for n in VERSION.split("."))
    write(OBSDIR / "global.ini",
          "[General]\nFirstRun=true\nLastVersion=%d\nConfirmOnExit=false\n"
          "[BasicWindow]\nWarnBeforeStoppingRecord=false\nWarnBeforeStartingStream=false\n"
          "[Basic]\nProfile=Rach2\nProfileDir=Rach2\nSceneCollection=Rach2\n"
          "SceneCollectionFile=Rach2\n" % (major << 24 | minor << 16 | patch))
    write(OBSDIR / "basic/profiles/Rach2/basic.ini",
          "[General]\nName=Rach2\n[Output]\nMode=Simple\n"
          "[SimpleOutput]\nFilePath=%s\nRecFormat2=mkv\nRecQuality=Stream\nStreamEncoder=x264\n"
          "RecEncoder=x264\nVBitrate=2500\nABitrate=160\n"
          "[Audio]\nSampleRate=%d\nChannelSetup=Stereo\n" % (RECORDINGS, RATE))
    write(OBSDIR / "basic/scenes/Rach2.json", json.dumps({
        "name": "Rach2", "current_scene": "Scene", "current_program_scene": "Scene",
        "scene_order": [{"name": "Scene"}],
        "sources": [{"id": "scene", "versioned_id": "scene", "name": "Scene",
                     "settings": {"id_counter": 0, "items": []}}],
        "DesktopAudioDevice1": {"id": "pulse_output_capture", "versioned_id": "pulse_output_capture",
                                "name": "Desktop Audio", "settings": {"device_id": "default"}}}))
    write(OBSDIR / "plugin_config/obs-websocket/config.json", json.dumps({
        "alerts_enabled": False, "auth_required": False, "first_load": False,
        "server_enabled": True, "server_password": "", "server_port": PORT}))
    chown_tree(OBSDIR)


# ---------------------------------------------------------------------------
# The guest's rows.


def tone(path):
    """Write TONE_SECONDS of a sine of TONE_HZ at TONE_DBFS, stereo 16-bit
    PCM at RATE, as a WAV file at `path`."""
    amplitude = 32767 * 10 ** (TONE_DBFS / 20)
    frames = RATE * TONE_SECONDS
    samples = bytearray()
    for i in range(frames):
        value = int(round(amplitude * math.sin(2 * math.pi * TONE_HZ * i / RATE)))
        samples += struct.pack("<hh", value, value)
    head = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", 36 + len(samples), b"WAVE", b"fmt ", 16, 1, 2,
                       RATE, RATE * 4, 4, 16, b"data", len(samples))
    path.write_bytes(head + bytes(samples))
    path.chmod(0o644)


def build_pattern():
    """Build the pattern client from the ScreenCast sources the scenario put
    in SCREENCAST, as tests/graphics/screencast/cc.sh does, and give its
    path. GCC builds it: /bin/cc is TinyCC, which links only statically, and
    the root's pkgconf does not search the multiarch directory where Debian
    keeps wayland-client.pc."""
    out = SCREENCAST / "bin"
    out.mkdir(exist_ok=True)
    xml = "/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml"
    env = dict(os.environ, PATH="/usr/local/bin:/usr/bin:/bin",
               PKG_CONFIG_PATH="/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig")
    flags = (subprocess.run(["pkg-config", "--cflags", "--libs", "wayland-client"],
                            stdout=subprocess.PIPE, text=True, check=False, env=env).stdout.split())
    for line in (["wayland-scanner", "client-header", xml, str(out / "xdg-shell-client-protocol.h")],
                 ["wayland-scanner", "private-code", xml, str(out / "xdg-shell-protocol.c")],
                 ["gcc", "-std=gnu99", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(out), "-I",
                  str(SCREENCAST), "-o", str(out / "pattern"), str(SCREENCAST / "pattern.c"),
                  str(out / "xdg-shell-protocol.c")] + flags):
        run = subprocess.run(line, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             check=False, env=env)
        if run.returncode != 0:
            raise Failed("%s: status %d: %s" % (line[0], run.returncode, run.stdout.strip()[-600:]))
    for path in (SCREENCAST, out, out / "pattern"):
        path.chmod(0o755)
    return out / "pattern"


class Run:
    """The rows of one case and what they leave for the next."""

    def __init__(self, name, warmup=WARMUP_SECONDS):
        self.name = name
        self.warmup = warmup
        self.home = Home()
        self.state = None
        self.size = None
        self.obs = None
        self.ws = None
        self.pattern = None
        self.client = None

    def prepare(self):
        """Keep the home's configuration aside, write the case's, make the
        recordings' directory empty and build the pattern client."""
        self.home.keep()
        write_config()
        if RECORDINGS.exists():
            shutil.rmtree(RECORDINGS)
        RECORDINGS.mkdir(mode=0o755)
        os.chown(RECORDINGS, UID, UID)
        self.pattern = build_pattern()

    def row_session(self):
        """Prepare the home and the client, start the session through the
        supervisor and read its output's size."""
        self.prepare()
        gen = session_start(self.name)
        serving = re.search(r"^serving (\S+) (\d+)$", desktopctl("wait", gen), re.M)
        if not serving or serving.group(1) != self.name:
            raise Failed("generation %s does not serve %s" % (gen, self.name))
        pid = int(serving.group(2))
        self.state = {"wayland": socket_of(pid), "bus": bus_of(pid)}
        self.size = output_size(self.state["wayland"])
        return "%s generation %s, compositor %d on %s, output %dx%d" % (
            self.name, gen, pid, self.state["wayland"], self.size[0], self.size[1])

    def row_here(self):
        """Prepare the home and the client in the session the probe runs in,
        whose environment names its Wayland socket and bus, and read its
        output's size."""
        self.prepare()
        self.state = {"wayland": os.environ["WAYLAND_DISPLAY"],
                      "bus": os.environ["DBUS_SESSION_BUS_ADDRESS"], "env": dict(os.environ)}
        self.size = output_size(self.state["wayland"])
        return "%s's session on %s, output %dx%d" % (USER, self.state["wayland"], self.size[0],
                                                     self.size[1])

    def row_start(self):
        """Start OBS in the session, as its menu's entry does, and wait for
        its window."""
        self.obs = user_start(["obs"], self.state, WORK / "obs.out").pid
        app_id, title = toplevel(self.state["wayland"], self.obs)
        return "OBS pid %d, toplevel %s \"%s\"" % (self.obs, app_id, title)

    def settle(self, drawn=False):
        """Capture the output until SETTLE_CAPTURES captures in a row, each
        half a second after the last, are the same, and give the last; when
        `drawn`, until the last also shows the desktop's background in its
        bottom-right corner and, in Xfce, the panel, the dock and the first
        icon."""
        settled, same, shown = None, 0, False
        while same < SETTLE_CAPTURES - 1 or (drawn and not shown):
            pause(0.5)
            rows, black, panel = screen_rows(self.state["wayland"])
            shown = not black and (panel or self.name != "xfce")
            same = same + 1 if settled is not None and differ(rows, settled) <= SAME_ROWS else 0
            settled = rows
        return settled

    def row_menu(self):
        """Have the scenario start OBS from the session's menu, wait for its
        window and name the processes that started it. The scenario presses
        the menu's key once the screen has settled with the desktop drawn,
        since what a desktop still draws takes the keyboard from the menu or
        changes the screen as much as the menu does, and types OBS's name once
        the screen has changed from what settled and settled again, the menu
        drawn whole with its search field. While OBS has not started, each new process of the
        desktop user's is reported."""
        before = {p["pid"] for p in procs()}
        settled = self.settle(drawn=True)
        say("obs: ready: menu")
        while differ(screen_rows(self.state["wayland"])[0], settled) <= MENU_ROWS:
            pause(0.2)
        self.settle()
        say("obs: ready: type")
        reported = set()
        while True:
            mine = [p for p in procs() if p["uid"] == UID and p["pid"] not in before and
                    p["state"] != "Z"]
            found = [p for p in mine if p["comm"] == "obs"]
            if found:
                break
            for p in mine:
                if p["pid"] not in reported:
                    say("obs: started: %d %s" % (p["pid"], " ".join(p["argv"])[:200] or p["comm"]))
                    reported.add(p["pid"])
            pause(0.2)
        self.obs = min(found, key=lambda p: p["pid"])["pid"]
        app_id, title = toplevel(self.state["wayland"], self.obs)
        chain = ancestry(self.obs)
        names = [name for _, name in chain]
        if os.getpid() in [pid for pid, _ in chain]:
            raise Failed("OBS, pid %d, was started by the probe: %s" % (self.obs, " < ".join(names)))
        return "OBS pid %d, toplevel %s \"%s\", started by %s" % (
            self.obs, app_id, title, " < ".join(names[1:6]))

    def row_setup(self):
        """Through OBS's WebSocket server: its version, the canvas at the
        output's size and FPS, the Simple output mode with x264 into
        Matroska, the screen's source and Desktop Audio on the default
        sink's monitor; then wait until the source has the output's size."""
        self.ws = ws = connect(self.obs)
        version = ws.request("GetVersion")
        if version.get("obsVersion") != VERSION:
            raise Failed("OBS is %s, not %s" % (version.get("obsVersion"), VERSION))
        width, height = self.size
        ws.request("SetVideoSettings", {"baseWidth": width, "baseHeight": height, "outputWidth": width,
                                        "outputHeight": height, "fpsNumerator": FPS,
                                        "fpsDenominator": 1})
        video = ws.request("GetVideoSettings")
        want = {"baseWidth": width, "baseHeight": height, "outputWidth": width,
                "outputHeight": height, "fpsNumerator": FPS, "fpsDenominator": 1}
        if any(video.get(k) != v for k, v in want.items()):
            raise Failed("the video settings are %s, not %s" % (json.dumps(video), json.dumps(want)))
        output = (("Output", "Mode", "Simple"), ("SimpleOutput", "StreamEncoder", "x264"),
                  ("SimpleOutput", "RecQuality", "Stream"), ("SimpleOutput", "RecFormat2", "mkv"),
                  ("SimpleOutput", "FilePath", str(RECORDINGS)))
        for category, name, value in output:
            ws.request("SetProfileParameter", {"parameterCategory": category, "parameterName": name,
                                               "parameterValue": value})
            got = ws.request("GetProfileParameter", {"parameterCategory": category,
                                                     "parameterName": name})
            if got.get("parameterValue") != value:
                raise Failed("the profile's %s %s is %r, not %r" % (category, name,
                                                                   got.get("parameterValue"), value))
        kinds = ws.request("GetInputKindList", {"unversioned": True}).get("inputKinds", [])
        kind = next((k for k in SCREEN_KINDS if k in kinds), None)
        if kind is None:
            raise Failed("OBS offers no PipeWire screen source: %s" % " ".join(sorted(kinds)))
        scene = ws.request("GetCurrentProgramScene")
        scene = scene.get("sceneName") or scene.get("currentProgramSceneName")
        ws.request_on_graphics("CreateInput", {"sceneName": scene, "inputName": "Screen",
                                               "inputKind": kind,
                                               "inputSettings": {"ShowCursor": False},
                                               "sceneItemEnabled": True})
        sink = as_user(["pactl", "get-default-sink"], self.state)
        if sink.returncode != 0 or not sink.stdout.strip():
            raise Failed("pactl get-default-sink: status %d: %s" % (sink.returncode, sink.stdout.strip()))
        monitor = sink.stdout.strip() + ".monitor"
        desktop = ws.request("GetSpecialInputs").get("desktop1")
        if not desktop:
            raise Failed("OBS has no Desktop Audio")
        ws.request("SetInputSettings", {"inputName": desktop, "inputSettings": {"device_id": monitor}})
        got = ws.request("GetInputSettings", {"inputName": desktop})
        if got.get("inputKind") != "pulse_output_capture" or \
                got.get("inputSettings", {}).get("device_id") != monitor:
            raise Failed("Desktop Audio is %s" % json.dumps(got))
        ws.request("SetInputMute", {"inputName": desktop, "inputMuted": False})
        ws.request("SetInputVolume", {"inputName": desktop, "inputVolumeMul": 1.0})
        item = ws.request("GetSceneItemId", {"sceneName": scene, "sourceName": "Screen"})["sceneItemId"]
        shown = None
        while True:
            transform = ws.request("GetSceneItemTransform", {"sceneName": scene,
                                                             "sceneItemId": item})["sceneItemTransform"]
            got = (int(transform.get("sourceWidth", 0)), int(transform.get("sourceHeight", 0)))
            if got == self.size:
                break
            if got != shown:
                say("obs: source: %dx%d, waiting for %dx%d" % (got + self.size))
                shown = got
            if not alive(self.obs):
                raise Failed("OBS ended while its source was %dx%d" % got)
            pause(0.2)
        return "OBS %s: canvas %dx%d at %d fps, Simple x264 into mkv, source %s %dx%d, " \
               "Desktop Audio on %s" % (VERSION, width, height, FPS, kind, got[0], got[1], monitor)

    def row_record(self):
        """Draw the pattern with its marks full screen, record the warm-up's
        seconds, if any, and remove the file, record SECONDS with the tone played into the
        default sink, and keep the file as RECORDING."""
        ws = self.ws
        log = WORK / "pattern.log"
        self.client = user_start([str(self.pattern), "-f", "-m"], self.state, log)
        want = "pattern: drawing %dx%d fullscreen marks" % self.size
        while True:
            text = log.read_text()
            drawn = re.findall(r"^pattern: drawing .*$", text, re.M)
            if drawn and drawn[-1] == want:
                break
            if self.client.poll() is not None:
                raise Failed("the pattern client ended with status %d: %s" % (self.client.returncode,
                                                                            text.strip()[-400:]))
            pause(0.2)
        sink = as_user(["pactl", "get-default-sink"], self.state).stdout.strip()
        for line in (["pactl", "set-sink-mute", sink, "0"], ["pactl", "set-sink-volume", sink, "100%"]):
            run = as_user(line, self.state)
            if run.returncode != 0:
                raise Failed("%s: status %d: %s" % (" ".join(line), run.returncode, run.stdout.strip()))
        wav = WORK / "tone.wav"
        tone(wav)
        if self.warmup > 0:
            self.start_recording()
            path = self.stop_recording(self.warmup)[0]
            if path and Path(path).is_file():
                Path(path).unlink()
        before = ws.request("GetStats")
        self.start_recording()
        player = user_start(["paplay", "--device=" + sink, str(wav)], self.state, WORK / "paplay.log")
        path, duration, stats = self.stop_recording(SECONDS)
        if player.wait() != 0:
            raise Failed("paplay: status %d: %s" % (player.returncode,
                                                    (WORK / "paplay.log").read_text().strip()))
        if not path or not Path(path).is_file():
            raise Failed("OBS wrote no file: %r" % path)
        shutil.copyfile(path, RECORDING)
        RECORDING.chmod(0o644)
        # The render counts are the session's; OBS resets the output's when a
        # recording starts.
        rendered, skipped = (stats.get(k, 0) - before.get(k, 0) for k in (
            "renderTotalFrames", "renderSkippedFrames"))
        return "%s, %d bytes, %d ms; while it recorded, OBS rendered %d frames, skipped %d, " \
               "output skipped %d of %d" % (
                   path, RECORDING.stat().st_size, duration, rendered, skipped,
                   stats.get("outputSkippedFrames", 0), stats.get("outputTotalFrames", 0))

    def start_recording(self):
        """Start OBS's recording and wait until its output is active."""
        self.ws.request("StartRecord")
        while not self.ws.request("GetRecordStatus").get("outputActive"):
            pause(0.2)

    def stop_recording(self, seconds):
        """Wait until the recording has lasted `seconds` by OBS's count, stop
        it and wait until its output is inactive. Return the file's path, the
        duration in ms, and OBS's GetStats read just before the stop."""
        ws = self.ws
        while True:
            status = ws.request("GetRecordStatus")
            if status.get("outputDuration", 0) >= seconds * 1000:
                break
            if not status.get("outputActive"):
                raise Failed("the recording stopped after %d ms" % status.get("outputDuration", 0))
            pause(0.2)
        stats = ws.request("GetStats")
        path = ws.request("StopRecord").get("outputPath", "")
        while ws.request("GetRecordStatus").get("outputActive"):
            pause(0.2)
        return path, status.get("outputDuration", 0), stats

    def stop(self):
        """Stop the pattern client by SIGTERM and OBS by SIGINT, and wait for
        them; keep OBS's log beside the probe's."""
        if self.ws is not None:
            self.ws.close()
            self.ws = None
        if self.client is not None and self.client.poll() is None:
            os.killpg(self.client.pid, signal.SIGTERM)
            self.client.wait()
        if self.obs is not None and alive(self.obs):
            # OBS ends cleanly on SIGINT, writing its configuration and log,
            # which restore then replaces; the case's bound ends a wait for
            # an OBS that never exits.
            os.kill(self.obs, signal.SIGINT)
            while alive(self.obs):
                pause(0.2)
        logs = sorted((OBSDIR / "logs").glob("*.txt")) if (OBSDIR / "logs").is_dir() else []
        if logs:
            shutil.copyfile(logs[-1], WORK / "obs.log")

    def row_restore(self):
        """Stop OBS and the client, and put back the home's configuration."""
        self.stop()
        differ = self.home.restore()
        if differ:
            raise Failed("the home differs from what the case found: %s" % ", ".join(differ[:8]))
        return "portal-wlr's and OBS's configuration as found, %d paths" % len(self.home.before or {})


def interrupt(signum, frame):
    """End the rows by an exception, so that restore runs, on a signal."""
    raise SystemExit("obs: signal %d" % signum)


def row(name, function):
    """Run one row and report it; give whether it held."""
    try:
        say("obs: result: %s: %s" % (name, function()))
        held = True
    except Failed as e:
        say("obs: failed: %s: %s" % (name, e))
        held = False
    except Exception as e:  # pylint: disable=broad-except
        traceback.print_exc()
        say("obs: failed: %s: %s: %s" % (name, type(e).__name__, e))
        held = False
    say("obs: done: %s" % name)
    return held


def rows(run, labels):
    """Run the rows `labels` of `run`, each once the rows before it held, and
    then restore; give the exit status."""
    for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(signum, interrupt)
    WORK.mkdir(mode=0o755, exist_ok=True)
    ok = True
    try:
        for label in labels:
            if ok:
                ok = row(label, getattr(run, "row_" + label))
            else:
                say("obs: failed: %s: an earlier row failed" % label)
                say("obs: done: %s" % label)
    finally:
        ok = row("restore", run.row_restore) and ok
    return 0 if ok else 1


def cmd_run(name):
    """Run the guest's rows of the case of session `name`."""
    return rows(Run(name), ("session", "menu", "setup", "record"))


def cmd_here(warmup):
    """Run the rows of the case in the session the probe runs in, with a
    warm-up of `warmup` seconds."""
    take_user()
    return rows(Run("here", warmup), ("here", "start", "setup", "record"))


# ---------------------------------------------------------------------------
# The judge, on the host.


def probe_streams(path):
    """Give the streams ffprobe reads in `path`."""
    run = subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", path],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=False)
    if run.returncode != 0:
        raise Failed("ffprobe: status %d: %s" % (run.returncode, run.stderr.strip()[-400:]))
    return json.loads(run.stdout).get("streams", [])


def decode(path, args, size, partial=False):
    """Run ffmpeg on `path` with the output `args` and give its raw output
    in pieces of `size` bytes. A partial last piece fails, as a cut video
    frame, or with `partial` is left out, as the audio's last part of a
    second. ffmpeg's errors go to a file of no name under TMPDIR, which
    tests/run sets to build/tmp, and not to a pipe, which a decoder's errors
    would fill while the judge waits on the output."""
    line = ["ffmpeg", "-v", "error", "-nostdin", "-i", path] + args + ["-"]
    with tempfile.TemporaryFile() as errors, \
            subprocess.Popen(line, stdout=subprocess.PIPE, stderr=errors) as dec:
        while True:
            data = dec.stdout.read(size)
            if not data:
                break
            if len(data) != size:
                if partial:
                    continue
                raise Failed("ffmpeg ended within a piece: %d of %d bytes" % (len(data), size))
            yield data
        if dec.wait() != 0:
            errors.seek(max(0, errors.seek(0, os.SEEK_END) - 400))
            raise Failed("ffmpeg: status %d: %s" % (dec.returncode,
                                                     errors.read().decode(errors="replace").strip()))


def cell(plane, x, y, size):
    """Give the mean luma of the middle half, each way, of the square cell
    of `size` pixels at `x`, `y`, as pattern.h's pattern_cell_mean."""
    q = size // 4
    return int(plane[y + q:y + q + size // 2, x + q:x + q + size // 2].mean())


def read_marks(plane, width, height):
    """Read pattern.h's marks and bar from a luma plane: give the set of the
    marks found with their own code in place, and the step or None."""
    found = set()
    places = [(MARK_INSET, MARK_INSET), (width - MARK_INSET - MARK_SIZE, MARK_INSET),
              (MARK_INSET, height - MARK_INSET - MARK_SIZE),
              (width - MARK_INSET - MARK_SIZE, height - MARK_INSET - MARK_SIZE),
              ((width - MARK_SIZE) // 2, (height - MARK_SIZE) // 2)]
    for i, (x, y) in enumerate(places):
        code, bad = 0, False
        for k in range(MARK_GRID * MARK_GRID):
            mean = cell(plane, x + k % MARK_GRID * MARK_CELL, y + k // MARK_GRID * MARK_CELL, MARK_CELL)
            if mean >= WHITE:
                code |= 1 << k
            elif mean > BLACK:
                bad = True
        if not bad and code == MARK_CODES[i]:
            found.add(i)
    left, step = (width - BAR_WIDTH) // 2, 0
    for k in range(BAR_BITS):
        top = cell(plane, left + k * BAR_CELL, MARK_INSET, BAR_CELL)
        bottom = cell(plane, left + k * BAR_CELL, MARK_INSET + BAR_CELL, BAR_CELL)
        if top >= bottom + BIT_GAP:
            step |= 1 << k
        elif bottom < top + BIT_GAP:
            return found, None
    return found, step


def judge_tracks(path, width, height):
    """One H.264 track at the screen's size and one AAC track."""
    streams = probe_streams(path)
    video = [s for s in streams if s.get("codec_type") == "video"]
    audio = [s for s in streams if s.get("codec_type") == "audio"]
    names = ", ".join("%s %s" % (s.get("codec_type"), s.get("codec_name")) for s in streams)
    if len(video) != 1 or len(audio) != 1:
        raise Failed("the file has %d video and %d audio tracks: %s" % (len(video), len(audio), names))
    v, a = video[0], audio[0]
    if v.get("codec_name") != "h264" or (v.get("width"), v.get("height")) != (width, height):
        raise Failed("the video track is %s %sx%s, not h264 %dx%d" % (
            v.get("codec_name"), v.get("width"), v.get("height"), width, height))
    if a.get("codec_name") != "aac":
        raise Failed("the audio track is %s, not aac" % a.get("codec_name"))
    return "h264 %dx%d %s, aac %s Hz %s channels" % (width, height, v.get("pix_fmt"),
                                                     a.get("sample_rate"), a.get("channels"))


def judge_frames(path, width, height):
    """Decode the video track and read each frame's marks and step: give
    the frames, the first frame missing a mark with the marks it lacks, and
    the steps read, in order, None for a frame whose bar did not read."""
    import numpy

    frames, missing, steps = 0, None, []
    for data in decode(path, ["-map", "0:v:0", "-f", "rawvideo", "-pix_fmt", "gray"], width * height):
        plane = numpy.frombuffer(data, dtype=numpy.uint8).reshape(height, width)
        found, step = read_marks(plane, width, height)
        if len(found) != len(MARK_CODES) and missing is None:
            missing = (frames, [MARK_NAMES[i] for i in range(len(MARK_CODES)) if i not in found])
        steps.append(step)
        frames += 1
    return frames, missing, steps


def judge_tone(path):
    """The audio track's first channel, a second at a time: the strongest
    frequency within TONE_HZ_SLACK of TONE_HZ at a level within
    TONE_DB_SLACK of TONE_DBFS, for TONE_LEAST seconds or more."""
    import numpy

    window = numpy.hanning(RATE)
    held, seen = 0, []
    for data in decode(path, ["-map", "0:a:0", "-af", "pan=mono|c0=c0", "-ar", str(RATE),
                              "-f", "f32le"], RATE * 4, partial=True):
        x = numpy.frombuffer(data, dtype="<f4")
        spectrum = numpy.abs(numpy.fft.rfft(x * window))
        k = int(numpy.argmax(spectrum[1:])) + 1
        hz = k * RATE / len(x)
        amplitude = 2 * spectrum[k] / window.sum()
        db = 20 * math.log10(amplitude) if amplitude > 0 else -200.0
        good = abs(hz - TONE_HZ) <= TONE_HZ_SLACK and abs(db - TONE_DBFS) <= TONE_DB_SLACK
        held += good
        seen.append("%d Hz %.1f dB%s" % (hz, db, "" if good else " (no)"))
    detail = "; ".join(seen) or "no second of audio"
    if held < TONE_LEAST:
        raise Failed("%d seconds of %d Hz at %.0f dBFS, fewer than %d: %s" % (
            held, TONE_HZ, TONE_DBFS, TONE_LEAST, detail))
    return "%d seconds of %d Hz at %.0f dBFS: %s" % (held, TONE_HZ, TONE_DBFS, detail)


def cmd_judge(path, width, height, least_frames, least_steps):
    """Judge the recording at `path` of a `width` by `height` screen."""
    width, height, least_frames, least_steps = (int(n) for n in (width, height, least_frames,
                                                                 least_steps))
    ok = row("tracks", lambda: judge_tracks(path, width, height))
    seen = {}

    def marks():
        if width < MARK_MIN_W or height < MARK_MIN_H:
            raise Failed("a %dx%d screen holds no marks" % (width, height))
        seen["frames"], missing, seen["steps"] = judge_frames(path, width, height)
        if not seen["frames"]:
            raise Failed("the video track decoded to no frame")
        if missing is not None:
            raise Failed("frame %d of %d lacks the %s mark" % (missing[0], seen["frames"],
                                                               ", ".join(missing[1])))
        return "the five marks in place in each of %d frames" % seen["frames"]

    def advancing():
        if "steps" not in seen:
            raise Failed("no frame was read")
        read = [s for s in seen["steps"] if s is not None]
        back = next((i for i in range(1, len(read)) if read[i] < read[i - 1]), None)
        if back is not None:
            raise Failed("the step went back from %d to %d at the %dth frame read" % (
                read[back - 1], read[back], back))
        distinct = len(set(read))
        detail = "%d of %d frames read, %d distinct steps from %s to %s" % (
            len(read), seen["frames"], distinct, read[0] if read else "-", read[-1] if read else "-")
        if len(read) < least_frames or distinct < least_steps:
            raise Failed("%s; at least %d frames and %d steps wanted" % (detail, least_frames,
                                                                         least_steps))
        return detail

    ok = row("marks", marks) and ok
    ok = row("steps", advancing) and ok
    ok = row("tone", lambda: judge_tone(path)) and ok
    return 0 if ok else 1


def main():
    """Run the subcommand the arguments name."""
    if len(sys.argv) == 3 and sys.argv[1] == "run":
        return cmd_run(sys.argv[2])
    if len(sys.argv) in (2, 3) and sys.argv[1] == "here":
        return cmd_here(int(sys.argv[2]) if len(sys.argv) == 3 else WARMUP_SECONDS)
    if len(sys.argv) == 7 and sys.argv[1] == "judge":
        return cmd_judge(*sys.argv[2:])
    sys.exit("usage: obs.py run SESSION | obs.py here [WARMUP] | "
             "obs.py judge FILE WIDTH HEIGHT FRAMES STEPS")


if __name__ == "__main__":
    sys.exit(main())
