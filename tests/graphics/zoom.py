#!/usr/bin/python3
"""Drive Debian's Zoom in the Xfce session: its start from the session's menu,
its window, its sound and bus connections, its settings and its settings file;
and Zoom's public test meeting, joined without an account, with its test of
the camera, the speaker and the microphone.

`zoom.py start` and `zoom.py meeting` run the rows of the cases
machine.zoom.start and machine.zoom.meeting in their order. For each it
prints `zoom: result: NAME: ...` when it held or `zoom: failed: NAME: ...`
when it did not, and then `zoom: done: NAME`; it exits 0 when all held. The
zoom family's scenario follows the rows as its steps and judges the result
lines. The start case's preview row says on stderr what its waits see, as
Start.preview says. `zoom.py menu NAME` starts the program NAME from the menu
of the Xfce session that runs, as the start case starts Zoom, and exits 0 once
Enter is pressed on its entry; the native cases start foot with it.

The probe runs as root and acts on the session from outside it, as a person
at the machine does: it presses keys by writing them to the keyboard's event
device, which the kernel gives to the compositor as the keyboard's own, and
reaches the compositor through the session's Wayland socket, the toplevels by
wlr-foreign-toplevel-management, the pointer by wlr-virtual-pointer and the
screen by wlr-screencopy. Zoom is therefore started by the session's own
menu, or by its handler of meeting links, and the probe needs nothing of the
machine that runs the guest but, for the meeting, a network that reaches
zoom.us.
"""
import base64
import http.cookiejar
import json
import math
import mmap
import os
from pathlib import Path
import re
import select
import socket
import stat
import struct
import subprocess
import sys
import time
import traceback
import urllib.parse
import urllib.request
import zlib

UID = 1001
USER = "desktop"
HOME = Path("/home/desktop")
RUNTIME = Path("/run/user/%d" % UID)
CURRENT = Path("/run/rach2-desktop/current")
CONF = HOME / ".config/zoomus.conf"
ENTRY = Path("/usr/share/applications/Zoom.desktop")
OPT = "/opt/zoom/"
OUT = Path("/tmp/zoom-probe")
SESSION = "xfce"
TITLE = "Zoom Workplace"

# Linux's input event codes (linux/input-event-codes.h).
EV_SYN, EV_KEY = 0, 1
KEY_ENTER, KEY_LEFTMETA, BTN_LEFT = 28, 125, 0x110
KEYS = {"a": 30, "b": 48, "c": 46, "d": 32, "e": 18, "f": 33, "g": 34, "h": 35, "i": 23,
        "j": 36, "k": 37, "l": 38, "m": 50, "n": 49, "o": 24, "p": 25, "q": 16, "r": 19,
        "s": 31, "t": 20, "u": 22, "v": 47, "w": 17, "x": 45, "y": 21, "z": 44, " ": 57}

# The Settings button of Zoom 7.2.5's sign-in window, from the window's left
# and bottom edges, in pixels at scale 1.
SETTINGS_LEFT, SETTINGS_UP = 42, 57

# In Zoom 7.2.5's settings window, from its left and top edges at scale 1:
# the page "Video & effects" in the list of pages, and the rectangle (left,
# top, right, bottom) of the camera's preview that page shows above its
# tabs, with a margin of two pixels.
VIDEO_LEFT, VIDEO_DOWN = 98, 155
PREVIEW = (286, 42, 768, 314)

# Xfce's desktop drawn, on the screen: the panel along the top edge and the
# dock in the middle of the bottom one, each a bar of one colour through at
# least one BAR_PART of the screen's first or last row, and the first icon,
# which gives at least ICON_PIXELS pixels with more blue than red to the
# columns left of a tenth of the width, in the rows from a 25th to a quarter of
# the height, where the wallpaper has none.
BAR_PART = 8
ICON_COLUMNS, ICON_TOP, ICON_BOTTOM = 10, 25, 4
ICON_PIXELS = 500

# The Whisker menu's place: under the panel, whose height is less than one
# PANEL_PART of the screen's, and at most MENU_LEFT pixels from the left edge.
# The entry it selects among those that match what is typed is a bar of
# 44 rows across it; with no match, a notice of 36 rows stands over the bar.
PANEL_PART = 16
MENU_LEFT = 8
ENTRY_ROWS = range(16, 64)

# How many settled captures a press of the menu's key, or a name typed, has to
# show on the screen before the key is pressed again, and how many presses that
# show no menu with the program fail the row.
LOOKS = 10
PRESSES = 10

# How far, in pixels, the camera's picture may run past PREVIEW on each side.
# Zoom draws vtest's frames 5 rows below it, and they change with every
# frame, so the preview row judges the page drawn by the window outside
# PREVIEW grown by this much.
PREVIEW_MARGIN = 8

# How often, in seconds, the preview row's waits say what they see. They say
# it on stderr, which etude keeps as the probe's evidence however the probe
# ends and the scenario does not search; no output of the probe is progress
# of the case, so its gap bound still ends a wait that never does.
REPORT_SECONDS = 30

# The directory on the guest's disk where a run in QEMU keeps the newest
# capture of the preview row's waits. OUT is on the tmpfs of /tmp, which a
# guest that etude stops loses, while etude keeps the overlay of the guest's
# disk with a failed case's evidence.
HELD = Path("/var/tmp/zoom-probe")

# The most bytes of pictures a run in QEMU writes on stderr. etude-guest sends
# the probe's stdout and stderr together up to the invocation's
# output_max_bytes, 1 MiB for a scenario's command, and neither past it, when
# the scenario would wait for ever for a row's end on stdout.
PICTURE_BYTES = 512 * 1024

# The test meeting: the page that gives its link, the name Zoom joins it
# with, and the title of the meeting's toplevel.
TEST_PAGE = "https://zoom.us/test"
GUEST = "Rach2 Test"
MEETING = "Meeting"
CAMERA = "/dev/video0"

# The title of the window in which Zoom says that it could not join, and how
# often the probe opens the link before such a window fails the row. Zoom
# gave up a join so on a busy host after a minute and a half, and joined in
# 16 seconds when the link was opened again.
REFUSED = "Leave meeting"
JOINS = 3

# The window frames around Zoom's dialogs are labwc's: the session's default
# configuration of it, which names the theme, the directory of the themes,
# and the grey of a frame whose theme sets no colour.
LABWC = Path("/etc/xdg/rach2-xfce/labwc/rc.xml")
THEMES = Path("/usr/share/themes")
FRAME = (170, 170, 170)

# In Zoom 7.2.5's device test: the white of a dialog's contents, the grey of its
# level bar's empty track, and the widest its Yes button is in pixels; Next
# test's is 98. The track is 6 rows tall, and BAR_ROWS is the fewest rows of it
# the probe takes for a bar: the shadow of a notice of Zoom's over the dialog
# crosses the track's grey in a single row.
BODY = (255, 255, 255)
TRACK = (238, 238, 238)
YES_WIDTH = 80
BAR_ROWS = 3

# The widest a dialog's title is, from the dialog's left edge, in the
# camera's question, whose title is 224 pixels wide, and in the speaker's,
# 259; the microphone's is 413.
CAMERA_TITLE = 240
MIC_TITLE = 360

# The voice the level row plays and how often at most, the source Zoom records,
# the sink's monitor, which carries the playback mix, and the windows in which
# the row reads the mix for Zoom's replay, a window holding it when its largest
# sample reaches REPLAY_PEAK.
VOICE_SECONDS = 5
VOICES = 3
SOURCE = "oss_input"
MONITOR = "oss_output.monitor"
WINDOW_MS = 50
REPLAY_PEAK = 1000

# The setting the conf row changes: Settings, General, the 12-hour clock.
SETTING = "timeFormat12HoursEnable"

# Run by the desktop user: set key ARGV[2] of section [General] of the file
# ARGV[1] to ARGV[3], writing the file in place.
SET = """
import re, sys
path, key, value = sys.argv[1:]
with open(path, "r+") as f:
    text = f.read()
    line = "%s=%s" % (key, value)
    text, n = re.subn(r"(?m)^%s=.*$" % re.escape(key), line, text)
    if n == 0:
        text = text.replace("[General]\\n", "[General]\\n" + line + "\\n", 1)
    f.seek(0)
    f.write(text)
    f.truncate()
"""


class Failed(Exception):
    """A row that did not hold, with the reason."""


def say(line):
    """Print a line of the probe's report at once."""
    print(line, flush=True)


def note(line):
    """Print a line on stderr at once: what a wait sees, which no row judges."""
    print(line, file=sys.stderr, flush=True)


def pause(seconds):
    """Yield between two observations of a state that another process changes."""
    time.sleep(seconds)


# ---------------------------------------------------------------------------
# The session


def current():
    """Give the supervisor's state, the fields of /run/rach2-desktop/current."""
    try:
        text = CURRENT.read_text()
    except OSError:
        return {}
    return dict(line.partition(" ")[::2] for line in text.splitlines())


def desktopctl(*words):
    """Run desktopctl and give its reply; a refusal fails the row."""
    done = subprocess.run(["desktopctl", *words], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, check=False)
    reply = done.stdout.strip()
    if done.returncode != 0:
        raise Failed("desktopctl %s: %s%s" % (" ".join(words), reply, done.stderr.strip()))
    return reply


def session_start():
    """Have the supervisor run the Xfce session, and wait until it serves.

    A boot that starts the default desktop has it starting or serving
    already; any other state gets a request. Gives the generation.
    """
    while not current():
        pause(0.2)
    # A start runs the login window unless root has named an automatic login.
    desktopctl("autologin", USER)
    state = current()
    if state.get("session") == SESSION and state.get("state") in ("starting", "serving"):
        generation = state["generation"]
    else:
        if state.get("session", "none") != "none":
            session_stop()
        desktopctl("choose", SESSION)
        generation = desktopctl("start").split()[1]
    reply = desktopctl("wait", generation)
    if not reply.startswith("serving " + SESSION):
        raise Failed("generation %s: %s" % (generation, reply))
    return generation


def session_stop():
    """End the session through the supervisor and wait until it has ended
    and no process of Zoom's is left in it. The agents the session started
    as daemons, ssh-agent and gpg-agent, outlive it, as on Linux."""
    desktopctl("stop")
    while current().get("session") != "none" or any(uid == UID and exe.startswith(OPT)
                                                     for _, uid, exe, _ in processes()):
        pause(0.2)


def processes():
    """Give each process as (pid, uid, executable path, command name)."""
    found = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            uid = entry.stat().st_uid
            comm = (entry / "comm").read_text().strip()
        except OSError:
            continue
        try:
            exe = os.readlink(entry / "exe")
        except OSError:
            exe = ""
        found.append((int(entry.name), uid, exe, comm))
    return found


def environment(comm):
    """Give the environment of the desktop user's process named `comm`, once
    it runs: what a program the session starts inherits."""
    while True:
        for pid, uid, _, name in processes():
            if uid == UID and name == comm:
                try:
                    data = Path("/proc/%d/environ" % pid).read_bytes()
                except OSError:
                    continue
                pairs = (item.partition(b"=") for item in data.split(b"\0") if b"=" in item)
                env = {k.decode(): v.decode(errors="replace") for k, _, v in pairs}
                if "WAYLAND_DISPLAY" in env and "DBUS_SESSION_BUS_ADDRESS" in env:
                    return env
        pause(0.2)


def as_user(argv, env, raw=False):
    """Run `argv` as the desktop user with the session's environment `env`,
    and give its output, as bytes when `raw`; its failure fails the row."""
    done = subprocess.run(argv, env=env, user=UID, group=UID,
                          extra_groups=os.getgrouplist(USER, UID), cwd=str(HOME),
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, check=False)
    if done.returncode != 0:
        raise Failed("%s: status %d: %s" % (argv[0], done.returncode,
                                            done.stderr.decode(errors="replace").strip()[-300:]))
    return done.stdout if raw else done.stdout.decode(errors="replace")


def spawn(argv, env, stdin=subprocess.DEVNULL):
    """Start `argv` as the desktop user with the session's environment
    `env` and the input `stdin`, its output discarded, so that nothing it
    leaves running holds a pipe of the probe's; give the process."""
    return subprocess.Popen(argv, env=env, user=UID, group=UID,
                            extra_groups=os.getgrouplist(USER, UID), cwd=str(HOME),
                            stdin=stdin, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)


def private(directory):
    """Make `directory` when it is missing, reachable by the probe's user
    alone, and refuse it unless it is a directory of that user."""
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    found = os.lstat(directory)
    if not stat.S_ISDIR(found.st_mode) or found.st_uid != os.geteuid():
        raise Failed("%s is not a directory of uid %d" % (directory, os.geteuid()))
    os.chmod(directory, 0o700)


def evidence(name, data):
    """Write `data` as OUT/`name`, for the case's evidence, readable by the
    probe's user alone in a directory that only that user reaches, since a
    capture can hold the camera's picture of the room. OUT is made when it
    is missing and refused unless it is a directory of the probe's user."""
    private(OUT)
    fd = os.open(OUT / name, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, "wb") as f:
        os.fchmod(fd, 0o600)
        f.write(data)
    return OUT / name


def durable(directory, name, data):
    """Write `data` as `directory`/`name`, as evidence() writes OUT's files,
    through to the disk, so that a machine stopped at any moment leaves the
    old file or the new one whole: to a new name, synced, renamed over
    `name`, and the directory synced, which flushes the rename."""
    private(directory)
    new = directory / (name + ".new")
    fd = os.open(new, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, "wb") as f:
        os.fchmod(fd, 0o600)
        f.write(data)
        f.flush()
        os.fsync(fd)
    os.replace(new, directory / name)
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
    return directory / name


# ---------------------------------------------------------------------------
# Wayland


def wl_string(text):
    """Encode `text` as a Wayland string argument: length, bytes, NUL, padding."""
    data = text.encode() + b"\0"
    return struct.pack("=I", len(data)) + data + b"\0" * (-len(data) % 4)


def wl_text(body, offset):
    """Decode the string argument at `offset` of `body`; give it and the
    offset past it."""
    length = struct.unpack_from("=I", body, offset)[0]
    text = body[offset + 4:offset + 4 + max(length - 1, 0)].decode(errors="replace")
    return text, offset + 4 + (length + 3 & ~3)


class Wayland:
    """A client of the session's compositor, speaking the wire protocol.

    It binds only interfaces whose events carry no file descriptor, so a
    plain read takes every message.
    """

    def __init__(self, path):
        """Connect to the socket at `path` and read the globals."""
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.buf = b""
        self.last = 1
        self.handlers = {1: self._display}
        self.globals = {}
        self.registry = self.new(self._registry)
        self.send(1, 1, struct.pack("=I", self.registry))
        self.roundtrip()

    def close(self):
        """Close the connection, which ends every object made on it."""
        self.sock.close()

    def new(self, handler=None):
        """Give a new object id, whose events go to `handler`."""
        self.last += 1
        self.handlers[self.last] = handler
        return self.last

    def send(self, obj, opcode, body=b"", fds=()):
        """Send request `opcode` of object `obj` with arguments `body`."""
        data = struct.pack("=II", obj, (8 + len(body)) << 16 | opcode) + body
        if fds:
            socket.send_fds(self.sock, [data], list(fds))
        else:
            self.sock.sendall(data)

    def dispatch(self, timeout=None):
        """Read what the compositor sent, within `timeout` seconds when one
        is given, and call each event's handler. Say whether anything came."""
        if timeout is not None and not select.select([self.sock], [], [], timeout)[0]:
            return False
        data = self.sock.recv(65536)
        if not data:
            raise Failed("the compositor closed the connection")
        self.buf += data
        while len(self.buf) >= 8:
            obj, word = struct.unpack_from("=II", self.buf)
            size = word >> 16
            if size < 8:
                raise Failed("the compositor sent a message of %d bytes" % size)
            if len(self.buf) < size:
                break
            body, self.buf = self.buf[8:size], self.buf[size:]
            handler = self.handlers.get(obj)
            if handler is not None:
                handler(obj, word & 0xffff, body)
        return True

    def roundtrip(self):
        """Wait until the compositor has answered everything sent so far."""
        done = []
        callback = self.new(lambda *_: done.append(True))
        self.send(1, 0, struct.pack("=I", callback))  # wl_display.sync
        while not done:
            self.dispatch()

    def bind(self, interface, version, handler=None):
        """Bind the global `interface` at `version`, or its own if lower."""
        if interface not in self.globals:
            raise Failed("the compositor has no %s" % interface)
        name, have = self.globals[interface]
        obj = self.new(handler)
        self.send(self.registry, 0, struct.pack("=I", name) + wl_string(interface) +
                  struct.pack("=II", min(version, have), obj))
        return obj

    def _display(self, _obj, opcode, body):
        """Take wl_display's events: an error ends the probe's use of it."""
        if opcode == 0:  # error
            obj, code = struct.unpack_from("=II", body)
            raise Failed("wayland: error %d on object %d: %s" % (code, obj, wl_text(body, 8)[0]))
        if opcode == 1:  # delete_id
            self.handlers.pop(struct.unpack("=I", body)[0], None)

    def _registry(self, _obj, opcode, body):
        """Record each global's name and version by its interface."""
        if opcode == 0:
            name = struct.unpack_from("=I", body)[0]
            interface, offset = wl_text(body, 4)
            self.globals.setdefault(interface, (name, struct.unpack_from("=I", body, offset)[0]))


class Desktop:
    """The session's compositor as the probe uses it: its toplevels, a
    pointer of the probe's own and its screen."""

    def __init__(self, env):
        """Connect to the compositor the session's environment `env` names."""
        self.wl = Wayland(str(Path(env["XDG_RUNTIME_DIR"]) / env["WAYLAND_DISPLAY"]))
        self.tops = {}
        self.wl.bind("zwlr_foreign_toplevel_manager_v1", 1, self._manager)
        manager = self.wl.bind("zwlr_virtual_pointer_manager_v1", 1)
        self.pointer = self.wl.new()
        self.wl.send(manager, 0, struct.pack("=II", 0, self.pointer))  # the default seat
        self.shm = self.wl.bind("wl_shm", 1)
        self.output = self.wl.bind("wl_output", 1)
        self.copier = self.wl.bind("zwlr_screencopy_manager_v1", 1)
        self.wl.roundtrip()
        self.wl.roundtrip()

    def close(self):
        """Leave the compositor."""
        self.wl.close()

    def _manager(self, _obj, opcode, body):
        """Take a new toplevel's handle."""
        if opcode == 0:
            handle = struct.unpack("=I", body)[0]
            self.tops[handle] = {"title": "", "app_id": ""}
            self.wl.handlers[handle] = self._handle

    def _handle(self, obj, opcode, body):
        """Keep a toplevel's title and application id, and forget it once
        it closes."""
        top = self.tops.get(obj)
        if top is None:
            return
        if opcode == 0:
            top["title"] = wl_text(body, 0)[0]
        elif opcode == 1:
            top["app_id"] = wl_text(body, 0)[0]
        elif opcode == 6:  # closed
            del self.tops[obj]
            self.wl.send(obj, 7)  # destroy

    def toplevels(self, wait=0.0):
        """Give the toplevels now, after taking what came within `wait`
        seconds, each as (title, application id)."""
        if self.wl.dispatch(wait):
            self.wl.roundtrip()
        return sorted((t["title"], t["app_id"]) for t in self.tops.values())

    def dismiss(self, title):
        """Ask the toplevels titled `title` to close, as a press of the
        close button of their frames does."""
        for handle, top in self.tops.items():
            if top["title"] == title:
                self.wl.send(handle, 5)  # close
        self.wl.roundtrip()

    def click(self, x, y, size):
        """Move the pointer to `x`, `y` of the screen of `size` and press
        and release its left button.

        The pointer comes from a point 10 pixels off and then moves onto the
        target, as a hand moves it: Zoom's settings window on the Lenovo
        took no press whose pointer had jumped onto it in one motion."""
        width, height = size
        for px, py in ((min(x + 10, width - 1), min(y + 10, height - 1)), (x, y)):
            now = int(time.monotonic() * 1000) & 0xffffffff
            self.wl.send(self.pointer, 1, struct.pack("=IIIII", now, px, py, width, height))
            self.wl.send(self.pointer, 4)  # frame
            self.wl.roundtrip()
            pause(0.2)
        for state in (1, 0):
            now = int(time.monotonic() * 1000) & 0xffffffff
            self.wl.send(self.pointer, 2, struct.pack("=III", now, BTN_LEFT, state))
            self.wl.send(self.pointer, 4)
            self.wl.roundtrip()
            pause(0.1)

    def capture(self):
        """Give the screen as the compositor shows it: an Image."""
        got = {}

        def frame_event(_obj, opcode, body):
            """Take the frame's buffer parameters, flags and end."""
            if opcode == 0:
                got["buffer"] = struct.unpack("=IIII", body)
            elif opcode == 1:
                got["flags"] = struct.unpack("=I", body)[0]
            elif opcode == 2:
                got["ready"] = True
            elif opcode == 3:
                got["failed"] = True

        frame = self.wl.new(frame_event)
        self.wl.send(self.copier, 0, struct.pack("=IiI", frame, 0, self.output))
        while "buffer" not in got and "failed" not in got:
            self.wl.dispatch()
        if "failed" in got:
            raise Failed("the compositor refused to copy the screen")
        fmt, width, height, stride = got["buffer"]
        size = stride * height
        fd = os.memfd_create("zoom-capture")
        try:
            os.ftruncate(fd, size)
            pool, buffer = self.wl.new(), self.wl.new()
            self.wl.send(self.shm, 0, struct.pack("=Ii", pool, size), fds=[fd])
            self.wl.send(pool, 0, struct.pack("=IiiiiI", buffer, 0, width, height, stride, fmt))
            self.wl.send(frame, 0, struct.pack("=I", buffer))  # copy
            while "ready" not in got and "failed" not in got:
                self.wl.dispatch()
            if "failed" in got:
                raise Failed("the compositor did not copy the screen")
            with mmap.mmap(fd, size, prot=mmap.PROT_READ) as view:
                data = view[:]
            self.wl.send(buffer, 0)  # wl_buffer.destroy
            self.wl.send(pool, 1)  # wl_shm_pool.destroy
            self.wl.send(frame, 1)  # destroy
        finally:
            os.close(fd)
        return Image.of_shm(fmt, width, height, stride, data, got.get("flags", 0) & 1)

    def settled(self):
        """Give the screen once two captures half a second apart are the
        same."""
        last = self.capture()
        while True:
            pause(0.5)
            now = self.capture()
            if now.rgb == last.rgb:
                return now
            last = now

    def drawn(self):
        """Give the screen once Xfce's desktop is drawn: settled, with its
        panel, its dock and its first icon. The panel takes the menu's key only
        once it is up, and what the desktop still draws changes the screen as
        much as the menu does and takes the keyboard from it."""
        while True:
            now = self.settled()
            if now.desktop():
                return now

    def look(self, test):
        """Give the first of LOOKS settled captures that `test` takes, or
        None."""
        for _ in range(LOOKS):
            now = self.settled()
            if test(now):
                return now
        return None

    def start(self, name, shots=()):
        """Start a program from the session's menu, as a person does: open the
        menu with its key, type `name` and press Enter once the menu has
        selected an entry that matches. The key is pressed again when no menu
        shows at its place, or when the menu lists no match, which then closes
        it, and PRESSES presses in vain fail the row. Save the drawn desktop,
        the open menu and the menu with the name as those of `shots` that say
        `desktop`, `menu` and `typed`, a pair (which, file name) each. Give the
        drawn desktop."""
        device, shots = keyboard(), dict(shots)

        def keep(which, image):
            """Save `image` when `shots` has a name for it."""
            if which in shots:
                image.save(shots[which])

        before = self.drawn()
        keep("desktop", before)
        for _ in range(PRESSES):
            press(device, [KEY_LEFTMETA])
            shown = self.look(lambda now: menu_of(before, now))
            if shown is None:
                note("desktop: menu: not at its place after its key")
                continue
            keep("menu", shown)
            press(device, [KEYS[c] for c in name.lower()])
            typed = self.look(lambda now, shown=shown: lists_entry(before, shown, now))
            if typed is None:
                note("desktop: menu: no entry for %s after the name" % name)
                continue
            keep("typed", typed)
            press(device, [KEY_ENTER])
            return before
        raise Failed("the session's menu showed no entry for %s in %d presses of its key" %
                     (name, PRESSES))


class Image:
    """A screen capture: `width` by `height` pixels of red, green and blue
    bytes, the top row first."""

    # wl_shm's formats whose pixels are four bytes: the offsets of red,
    # green and blue in each.
    FORMATS = {0: (2, 1, 0), 1: (2, 1, 0), 0x34324241: (0, 1, 2), 0x34324258: (0, 1, 2)}

    def __init__(self, width, height, rgb):
        """Keep the pixels `rgb`."""
        self.width, self.height, self.rgb = width, height, rgb

    @classmethod
    def of_shm(cls, fmt, width, height, stride, data, inverted):
        """Make the image of a wl_shm buffer of format `fmt`, whose rows are
        the bottom first when `inverted`."""
        if fmt not in cls.FORMATS:
            raise Failed("the screen's copy has the format 0x%x, which the probe does not read" % fmt)
        rgb = bytearray(width * height * 3)
        order = range(height - 1, -1, -1) if inverted else range(height)
        for row, source in enumerate(order):
            line = data[source * stride:source * stride + width * 4]
            for channel, offset in enumerate(cls.FORMATS[fmt]):
                rgb[row * width * 3 + channel:(row + 1) * width * 3:3] = line[offset::4]
        return cls(width, height, bytes(rgb))

    def row(self, y):
        """Give row `y`'s bytes."""
        return self.rgb[y * self.width * 3:(y + 1) * self.width * 3]

    def pixel(self, x, y):
        """Give the pixel at `x`, `y` as (red, green, blue)."""
        at = (y * self.width + x) * 3
        return tuple(self.rgb[at:at + 3])

    def png(self):
        """Give the image as the bytes of a PNG file."""
        def chunk(kind, data):
            return struct.pack(">I", len(data)) + kind + data + \
                struct.pack(">I", zlib.crc32(kind + data))
        raw = b"".join(b"\0" + self.row(y) for y in range(self.height))
        return (b"\x89PNG\r\n\x1a\n" +
                chunk(b"IHDR", struct.pack(">IIBBBBB", self.width, self.height, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))

    def save(self, name):
        """Write the image as OUT/NAME.png, for the case's evidence, as
        evidence() writes it."""
        evidence(name + ".png", self.png())

    def crop(self, box):
        """Give the rectangle `box` (left, top, right, bottom, the last two
        inclusive) as an image of its own."""
        left, top, right, bottom = box
        rgb = b"".join(self.row(y)[left * 3:(right + 1) * 3] for y in range(top, bottom + 1))
        return Image(right - left + 1, bottom - top + 1, rgb)

    def differing(self, other, box):
        """Give how many pixels of the rectangle `box` (left, top, right,
        bottom, the last two inclusive) differ from `other`'s."""
        left, top, right, bottom = box
        count = 0
        for y in range(top, bottom + 1):
            mine = self.row(y)[left * 3:(right + 1) * 3]
            theirs = other.row(y)[left * 3:(right + 1) * 3]
            if mine != theirs:
                count += sum(mine[i:i + 3] != theirs[i:i + 3] for i in range(0, len(mine), 3))
        return count

    def colours(self, box):
        """Give how many distinct colours the rectangle `box` holds."""
        left, top, right, bottom = box
        return len({self.row(y)[x * 3:x * 3 + 3]
                    for y in range(top, bottom + 1) for x in range(left, right + 1)})

    def bar(self, y):
        """Give how many pixels in a row through the middle of row `y` have the
        middle one's colour."""
        row, middle = self.row(y), self.width // 2
        colour, left, right = self.pixel(middle, y), middle, middle + 1
        while left > 0 and tuple(row[left * 3 - 3:left * 3]) == colour:
            left -= 1
        while right < self.width and tuple(row[right * 3:right * 3 + 3]) == colour:
            right += 1
        return right - left

    def desktop(self):
        """Give whether the screen shows Xfce's panel, dock and first icon. A
        last row of one colour from end to end is no dock."""
        dock, blue_pixels = self.bar(self.height - 1), 0
        for y in range(self.height // ICON_TOP, self.height // ICON_BOTTOM):
            row = self.row(y)[:self.width // ICON_COLUMNS * 3]
            blue_pixels += sum(b > r for r, b in zip(row[::3], row[2::3]))
        return (self.bar(0) >= self.width // BAR_PART and
                self.width // BAR_PART <= dock < self.width and blue_pixels >= ICON_PIXELS)

    def changed(self, other):
        """Give, for each row and each column, how many of its pixels differ
        from `other`'s."""
        rows, columns = [0] * self.height, [0] * self.width
        for y in range(self.height):
            mine, theirs = self.row(y), other.row(y)
            if mine == theirs:
                continue
            for x in range(self.width):
                if mine[x * 3:x * 3 + 3] != theirs[x * 3:x * 3 + 3]:
                    rows[y] += 1
                    columns[x] += 1
        return rows, columns


def span(counts, least):
    """Give the first and last index whose count is at least `least`, or
    None when none is."""
    hits = [i for i, n in enumerate(counts) if n >= least]
    return (hits[0], hits[-1]) if hits else None


def window_of(before, after):
    """Give the rectangle (left, top, right, bottom) of the window that
    `after` shows and `before` does not: the rows and the columns of which a
    quarter or more changed. A panel's button and a clock change far less."""
    rows, columns = after.changed(before)
    across, down = span(columns, after.height // 4), span(rows, after.width // 4)
    if across is None or down is None:
        raise Failed("the screen shows no new window")
    return across[0], down[0], across[1], down[1]


def menu_of(before, after):
    """Give the rectangle of the session's menu when `after` shows it and
    `before`, the drawn desktop, does not, or None. The menu hangs under the
    panel from the screen's left edge, at least a quarter of the screen high
    and at most three quarters wide; a new window elsewhere is not the menu,
    nor are panels that come, whose change begins at the screen's first row."""
    try:
        left, top, right, bottom = window_of(before, after)
    except Failed:
        return None
    if left > MENU_LEFT or not 0 < top <= after.height // PANEL_PART:
        return None
    if bottom - top < after.height // 4 or right > after.width * 3 // 4:
        return None
    return left, top, right, bottom


def lists_entry(before, opened, typed):
    """Give whether `typed` shows the menu at the place it has in `opened`, the
    menu as it opened over the desktop `before`, with an entry selected for what
    was typed since: one bar across the menu, and no notice over it that
    nothing matches."""
    box = menu_of(before, opened)
    if menu_of(before, typed) != box:
        return False
    left, top, right, bottom = box
    across = [y for y in range(top, bottom + 1)
              if typed.differing(opened, (left, y, right, y)) * 4 >= (right - left + 1) * 3]
    return len(across) in ENTRY_ROWS


# ---------------------------------------------------------------------------
# The keyboard


def keyboard():
    """Give the event device of the machine's keyboard: the first whose
    keys include the letters and Enter."""
    for node in sorted(Path("/sys/class/input").glob("event*"),
                       key=lambda p: int(p.name[5:])):
        try:
            words = (node / "device/capabilities/key").read_text().split()
        except OSError:
            continue
        bits = int("".join(w.rjust(16, "0") for w in words) or "0", 16)
        if all(bits >> code & 1 for code in (KEY_ENTER, KEY_LEFTMETA, KEYS["z"], KEYS["m"])):
            return "/dev/input/" + node.name
    raise Failed("no keyboard among the event devices")


def press(device, codes):
    """Press and release each key of `codes` on the keyboard `device`, by
    writing its events, which the kernel injects as the keyboard's own."""
    with open(device, "wb", buffering=0) as f:
        for code in codes:
            for value in (1, 0):
                f.write(struct.pack("=qqHHi", 0, 0, EV_KEY, code, value) +
                        struct.pack("=qqHHi", 0, 0, EV_SYN, 0, 0))
                pause(0.05)


# ---------------------------------------------------------------------------
# Zoom


class Zoom:
    """Zoom's processes as the probe has seen them, the dead among them."""

    def __init__(self):
        """Begin with none seen."""
        self.seen = {}

    def scan(self):
        """Record the processes whose program is Zoom's and that run as the
        desktop user, all of them of the session the case started, and give
        those that run now as {pid: executable path}. A Zoom of another
        account is none of the case's."""
        now = {pid: exe for pid, uid, exe, _ in processes()
               if uid == UID and exe.startswith(OPT)}
        self.seen.update(now)
        return now

    def main(self):
        """Give the pid of the client itself, /opt/zoom/zoom, or None."""
        for pid, exe in sorted(self.scan().items()):
            if exe == OPT + "zoom":
                return pid
        return None


def kernel_log():
    """Give the kernel's log."""
    return subprocess.run(["dmesg"], stdout=subprocess.PIPE, text=True, errors="replace",
                          check=False).stdout


def bus_peers(env, bus):
    """Give the process id of each connection on `bus`, `--session` or
    `--system`, by its unique name, as the bus daemon knows it."""
    def call(method, *args):
        return as_user(["dbus-send", bus, "--print-reply", "--dest=org.freedesktop.DBus",
                        "/org/freedesktop/DBus", "org.freedesktop.DBus." + method, *args], env)
    peers = {}
    for name in re.findall(r'string "(:[0-9.]+)"', call("ListNames")):
        try:
            reply = call("GetConnectionUnixProcessID", "string:" + name)
        except Failed:
            continue  # the connection closed since the list was made
        found = re.search(r"uint32 (\d+)", reply)
        if found:
            peers[name] = int(found.group(1))
    return peers


class Case:
    """What the cases share: their rows in order, the session, Zoom's
    processes and the kernel's record of their faults."""

    ROWS = ()

    def __init__(self):
        """Begin with no session and no Zoom seen."""
        self.zoom = Zoom()
        self.env = None
        self.desk = None
        self.log_mark = 0

    def run(self):
        """Run each row, and give how many did not hold. A row that fails
        leaves the later ones to run on what there is."""
        failures = 0
        for name in self.ROWS:
            try:
                say("zoom: result: %s: %s" % (name, getattr(self, name)()))
            except Failed as e:
                failures += 1
                say("zoom: failed: %s: %s" % (name, e))
            except Exception:  # pylint: disable=broad-except
                failures += 1
                say("zoom: failed: %s: %s" % (name, traceback.format_exc().strip().splitlines()[-1]))
                traceback.print_exc()
            say("zoom: done: %s" % name)
        return failures

    def attach(self):
        """Read the session's environment from its panel, which starts the
        menu's programs, and connect to its compositor."""
        if self.desk is not None:
            self.desk.close()
        self.env = environment("xfce4-panel")
        self.desk = Desktop(self.env)

    def session(self):
        """The Xfce session serves, as the desktop user."""
        generation = session_start()
        self.attach()
        state = current()
        pid = int(state.get("pid", "0") or 0)
        owner = os.stat("/proc/%d" % pid).st_uid
        if owner != UID:
            raise Failed("the compositor, pid %d, runs as uid %d" % (pid, owner))
        return "%s generation %s, compositor %d as uid %d" % (SESSION, generation, pid, owner)

    def alive(self):
        """Fail the row when Zoom's client has ended."""
        if self.zoom.main() is None:
            raise Failed("Zoom's client, %szoom, has ended" % OPT)

    def faults(self):
        """The kernel logged no fault of a process of Zoom's."""
        self.zoom.scan()
        text = kernel_log()[self.log_mark:]
        killed = [int(pid) for pid in re.findall(r"vm: fault: killing pid (\d+)", text)]
        mine = sorted(set(pid for pid in killed if pid in self.zoom.seen))
        others = re.findall(r"isr: user exception: .*", text)
        if mine or others:
            raise Failed("the kernel logged faults of Zoom's pids %s and %d exceptions it "
                         "names no process for: %s" % (mine, len(others), "; ".join(others[:3])))
        return "%d processes of Zoom's seen, none in the kernel's fault records" % len(self.zoom.seen)


class Start(Case):
    """The rows of machine.zoom.start, in their order."""

    ROWS = ("session", "window", "pulse", "bus", "settings", "preview", "conf", "faults")

    def __init__(self, idle, etude=False):
        """Take the seconds Zoom is left alone before its Settings button
        is clicked, and whether etude runs the probe in QEMU, where the
        preview row's waits leave pictures also on stderr and in HELD,
        which etude keeps after it stops the case. The Lenovo's case keeps
        them in OUT alone, which it empties, since its camera sees the
        room."""
        super().__init__()
        self.idle = idle
        self.etude = etude
        self.mapped = None
        self.before = None
        self.box = None

    def launch(self):
        """Start Zoom from the session's menu, by its key and Zoom's name."""
        self.log_mark = len(kernel_log())
        self.before = self.desk.start("zoom", [(n, n) for n in ("desktop", "menu", "typed")])

    def window(self):
        """Zoom, started from its desktop entry by the menu, maps its
        toplevel."""
        if not ENTRY.exists():
            raise Failed("the root has no %s" % ENTRY)
        version = Path(OPT + "version.txt").read_text().strip()
        if self.desk is None:
            raise Failed("no session to start Zoom in")
        self.launch()
        while True:
            for title, app in self.desk.toplevels(0.5):
                if title == TITLE:
                    self.mapped = time.monotonic()
                    pid = self.zoom.main()
                    if pid is None:
                        raise Failed("a toplevel %s without the process %szoom" % (TITLE, OPT))
                    return "Zoom %s, toplevel \"%s\" of %s, pid %d" % (version, title, app, pid)
            self.zoom.scan()

    def pulse(self):
        """PulseAudio lists Zoom among its clients."""
        while True:
            self.alive()
            text = as_user(["pactl", "list", "clients"], self.env)
            for block in re.split(r"\n(?=Client #)", text):
                if re.search(r'application\.process\.binary = "zoom"', block):
                    name = re.search(r'application\.name = "([^"]*)"', block)
                    pid = re.search(r'application\.process\.id = "(\d+)"', block)
                    return "client \"%s\" of the binary zoom, process %s" % (
                        name.group(1) if name else "", pid.group(1) if pid else "?")
            pause(0.5)

    def bus(self):
        """The session bus and the system bus each have a connection whose
        process is Zoom's."""
        found = []
        for bus in ("--session", "--system"):
            while True:
                self.alive()
                mine = self.zoom.scan()
                names = sorted(n for n, pid in bus_peers(self.env, bus).items() if pid in mine)
                if names:
                    found.append("%s %s of pid %d" % (bus[2:], names[0],
                                                     bus_peers(self.env, bus)[names[0]]))
                    break
                pause(0.5)
        return ", ".join(found)

    def settings(self):
        """After the idle time, a click on the Settings button opens Zoom's
        settings, and the capture shows them."""
        if self.mapped is None:
            raise Failed("Zoom has no window to click in")
        while time.monotonic() - self.mapped < self.idle:
            self.alive()
            if TITLE not in [t for t, _ in self.desk.toplevels(1.0)]:
                raise Failed("Zoom's toplevel closed while it was left alone")
        shown = self.desk.capture()
        shown.save("zoom")
        left, top, right, bottom = window_of(self.before, shown)
        x, y = left + SETTINGS_LEFT, bottom - SETTINGS_UP
        known = set(self.desk.toplevels())
        self.desk.click(x, y, (shown.width, shown.height))
        while True:
            self.alive()
            new = [t for t in self.desk.toplevels(0.5) if t not in known]
            if new:
                break
        # The window is drawn once two captures in a row are the same.
        last, opened = shown, None
        while opened is None:
            pause(0.5)
            now = self.desk.capture()
            if now.rgb == last.rgb and now.rgb != shown.rgb:
                opened = now
            last = now
        opened.save("settings")
        box = self.box = window_of(shown, opened)
        return ("after %d s, a click at %d,%d of the window %d,%d to %d,%d opened \"%s\", "
                "drawn at %d,%d to %d,%d" % ((self.idle, x, y, left, top, right, bottom,
                                             new[0][0]) + box))

    def preview(self):
        """The page "Video & effects" of Zoom's settings shows the camera's
        preview, changing: vtest's frames."""
        if self.box is None:
            raise Failed("Zoom's settings are not open")
        left, top = self.box[0], self.box[1]
        shown = self.desk.capture()
        x, y = left + VIDEO_LEFT, top + VIDEO_DOWN
        self.desk.click(x, y, (shown.width, shown.height))
        clicked = told = time.monotonic()
        reports = pictured = 0
        area = (left + PREVIEW[0], top + PREVIEW[1], left + PREVIEW[2], top + PREVIEW[3])
        pixels = (area[2] - area[0] + 1) * (area[3] - area[1] + 1)
        framed = (max(area[0] - PREVIEW_MARGIN, self.box[0]),
                  max(area[1] - PREVIEW_MARGIN, self.box[1]),
                  min(area[2] + PREVIEW_MARGIN, self.box[2]),
                  min(area[3] + PREVIEW_MARGIN, self.box[3]))

        def report(wait, now, last, since, base):
            """Once REPORT_SECONDS have passed since the last report, say
            on stderr what wait `wait` sees in the capture `now`: the
            pixels of the window and of the preview that changed since
            `last`, the capture before it, their difference, those of the
            window outside the preview and its margin, which the first
            wait needs to be 0, and where on the screen any changed;
            those of the preview that changed since `since`, the capture
            the wait measures from, which `base` names; the toplevels'
            titles; and the click and the colour under it.

            Then keep `now` as preview-wait.png in OUT and, under etude, in
            HELD, and at reports 1, 2, 4, 8 and on, which spread a long
            stall's pictures over it, write the window's picture on stderr
            as a line `zoom: preview: picture N of the window ...: BASE64`,
            a PNG, while the pictures stay within PICTURE_BYTES. None of it
            ends the wait, so a capture that cannot be kept is said and
            passed over."""
            nonlocal told, reports, pictured
            if time.monotonic() - told < REPORT_SECONDS:
                return
            reports += 1
            window, inside = now.differing(last, self.box), now.differing(last, area)
            beyond = window - now.differing(last, framed)
            rows, columns = now.changed(last)
            across, down = span(columns, 1), span(rows, 1)
            extent = ("%d,%d to %d,%d" % (across[0], down[0], across[1], down[1])
                      if across else "none")
            note("zoom: preview: report %d, wait %d at %s, %d s after the click: since the last "
                 "capture %d pixels of the window and %d of the preview changed, %d outside it, "
                 "%d outside it and its margin of %d, within %s; %d of the preview's %d since "
                 "%s; toplevels %s; the click at %d,%d, %d,%d of the window, on %d,%d,%d" %
                 ((reports, wait, time.strftime("%H:%M:%S"), time.monotonic() - clicked,
                   window, inside, window - inside, beyond, PREVIEW_MARGIN, extent,
                   now.differing(since, area), pixels,
                   base,
                   ", ".join('"%s"' % title for title, _ in self.desk.toplevels()) or "none",
                   x, y, VIDEO_LEFT, VIDEO_DOWN) + now.pixel(x, y)))
            try:
                data = now.png()
                evidence("preview-wait.png", data)
                if self.etude:
                    durable(HELD, "preview-wait.png", data)
            except (OSError, Failed) as e:
                note("zoom: preview: the newest capture was not kept: %s" % e)
            if self.etude and reports & (reports - 1) == 0:
                picture = base64.b64encode(now.crop(self.box).png()).decode()
                if pictured + len(picture) <= PICTURE_BYTES:
                    pictured += len(picture)
                    note("zoom: preview: picture %d of the window %d,%d to %d,%d, a PNG in "
                         "base64: %s" % ((reports,) + self.box + (picture,)))
                else:
                    note("zoom: preview: picture %d left out: its %d bytes would pass the "
                         "%d of PICTURE_BYTES" % (reports, len(picture), PICTURE_BYTES))
            told = time.monotonic()

        # The page is drawn once the window outside the preview and its
        # margin stays as it is between two captures; the preview then
        # changes with each frame.
        last = self.desk.capture()
        while True:
            self.alive()
            pause(0.5)
            now = self.desk.capture()
            if now.differing(last, self.box) == now.differing(last, framed) and \
                    now.differing(shown, area) > 0:
                break
            report(1, now, last, shown, "the capture before the click")
            last = now
        # Zoom may hold the camera's first frame while the stream starts,
        # for a second and more when the guest runs slowly: the captures
        # begin with the first frame after it.
        first = now
        while now.differing(first, area) < pixels // 4:
            self.alive()
            pause(0.5)
            last, now = now, self.desk.capture()
            report(2, now, last, first, "the page was drawn")
        frames = [now]
        for _ in range(2):
            pause(1.0)
            frames.append(self.desk.capture())
        frames[0].save("preview-1")
        frames[-1].save("preview-3")
        moved = [b.differing(a, area) for a, b in zip(frames, frames[1:])]
        colours = frames[-1].colours(area)
        if min(moved) < pixels // 4 or colours < 16:
            raise Failed("the preview's %d pixels at %d,%d changed by %s between three captures "
                         "a second apart and hold %d colours" % ((pixels,) + area[:2] +
                                                                 (moved, colours)))
        return ("a click at %d,%d opened the video page, whose preview's %d pixels at %d,%d "
                "changed by %d and %d in two seconds and hold %d colours" %
                ((x, y, pixels) + area[:2] + tuple(moved) + (colours,)))

    def conf(self):
        """The desktop user owns Zoom's settings file and can write it, and
        a setting changed in it is there in a second session.

        The session ends first, and Zoom with it, so that the change is the
        user's alone and the second session's start, which copies
        /etc/skel over nothing the home has, is what could lose it. The
        file is read as the user, who controls its path."""
        if not CONF.exists():
            raise Failed("the desktop user has no %s" % CONF)
        owner = os.lstat(CONF).st_uid
        if owner != UID:
            raise Failed("%s belongs to uid %d" % (CONF, owner))
        session_stop()
        found = re.search(r"(?m)^%s=(\w+)$" % SETTING, as_user(["cat", str(CONF)], self.env))
        old = found.group(1) if found else "true"
        new = "false" if old == "true" else "true"
        as_user(["python3", "-c", SET, str(CONF), SETTING, new], self.env)
        generation = session_start()
        self.attach()
        text = as_user(["cat", str(CONF)], self.env)
        owner = os.lstat(CONF).st_uid
        if owner != UID:
            raise Failed("%s belongs to uid %d in the second session" % (CONF, owner))
        if not re.search(r"(?m)^%s=%s$" % (SETTING, new), text):
            raise Failed("%s was set to %s, but the second session, generation %s, has %s" %
                         (SETTING, new, generation, re.findall(r"(?m)^%s=.*$" % SETTING, text)))
        if not re.search(r"(?m)^enableWaylandShare=true$", text):
            raise Failed("the second session's %s lost enableWaylandShare=true" % CONF)
        return ("%s of uid %d: %s set from %s to %s by uid %d, kept in the second session, "
                "generation %s" % (CONF, owner, SETTING, old, new, UID, generation))

# ---------------------------------------------------------------------------
# The test meeting


def meeting_link():
    """Ask zoom.us for a link to its public test meeting, as the page
    https://zoom.us/test does when its Join button is pressed: the page's
    cookies, the CSRF token /csrf_js gives, then /test/prejoin2. Give the
    meeting's number and password."""
    jar = http.cookiejar.CookieJar()
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
    opener.addheaders = [("User-Agent", "Mozilla/5.0 (X11; Linux x86_64)")]

    def fetch(url, headers=None):
        """POST to `url` with `headers`, or GET it without, and give the body."""
        data = None if headers is None else b""
        request = urllib.request.Request(url, data=data, headers=headers or {})
        try:
            with opener.open(request, timeout=120) as reply:
                return reply.read().decode(errors="replace")
        except OSError as e:
            raise Failed("%s: %s" % (url, e)) from e

    fetch(TEST_PAGE)
    token = fetch("https://zoom.us/csrf_js", {"FETCH-CSRF-TOKEN": "1"}).partition(":")[2].strip()
    if not token:
        raise Failed("https://zoom.us/csrf_js gave no token")
    text = fetch(TEST_PAGE + "/prejoin2", {"ZOOM-CSRFTOKEN": token, "Referer": TEST_PAGE,
                                           "X-Requested-With": "XMLHttpRequest"})
    try:
        url = json.loads(text)["result"]["url"]
    except (ValueError, KeyError, TypeError) as e:
        raise Failed("%s/prejoin2 answered %r" % (TEST_PAGE, text[:200])) from e
    found = re.search(r"/j/(\d+)\?pwd=([\w.-]+)", url)
    if not found:
        raise Failed("%s/prejoin2 gave no meeting in its link" % TEST_PAGE)
    return found.groups()


def voice():
    """Write OUT/voice.raw, a speech-like signal of VOICE_SECONDS as 16-bit
    stereo at 48000 Hz, and give its path.

    Zoom's noise suppression removes a steady tone, so the signal is a
    harmonic tone whose pitch glides between 120 and 220 Hz, in syllables of
    250 ms with 100 ms of silence between them."""
    rate, peak = 48000, 9000
    data = bytearray()
    phase = 0.0
    for i in range(rate * VOICE_SECONDS):
        t = i / rate
        phase += 2 * math.pi * (170 + 50 * math.sin(2 * math.pi * 0.7 * t)) / rate
        syllable = t % 0.35
        envelope = math.sin(math.pi * syllable / 0.25) if syllable < 0.25 else 0.0
        value = int(peak * envelope * sum(math.sin(k * phase) / k for k in range(1, 12)))
        data += struct.pack("<hh", value, value)
    return evidence("voice.raw", bytes(data))


def peaks(data, window):
    """Give the largest magnitude of each `window` samples of the 16-bit
    mono `data`."""
    samples = struct.unpack("<%dh" % (len(data) // 2), data[:len(data) // 2 * 2])
    return [max(map(abs, samples[i:i + window])) for i in range(0, len(samples) - window + 1,
                                                                   window)]


def runs(row, colour, least):
    """Give (first, last) of the first run of `least` or more pixels of
    `colour` in `row`, a row's bytes, or None."""
    at = row.find(bytes(colour) * least)
    while at >= 0 and at % 3:
        at = row.find(bytes(colour) * least, at + 1)
    if at < 0:
        return None
    end = at
    while row[end:end + 3] == bytes(colour):
        end += 3
    return at // 3, end // 3 - 1


def frames():
    """Give the colours labwc draws a window's frame in, active or not, as
    the theme its configuration names sets them, and its default beside
    them."""
    found = {FRAME}
    try:
        name = re.search(r"<theme>.*?<name>([^<]+)</name>", LABWC.read_text(), re.S)
    except OSError:
        name = None
    for part in ("openbox-3", "labwc"):
        try:
            text = (THEMES / name.group(1) / part / "themerc").read_text() if name else ""
        except OSError:
            continue
        for colour in re.findall(r"(?m)^window\.(?:\*|active|inactive)\.border\.color:\s*"
                                 r"#([0-9a-fA-F]{6})", text):
            found.add(tuple(bytes.fromhex(colour)))
    return found


def blue(pixel):
    """Say whether `pixel` is the blue of Zoom's buttons and level bar, as
    drawn, pressed or under the pointer; the blue fringes of text are
    paler."""
    red, green, b = pixel
    return b >= 190 and red < 40 and 80 < green < 130


def longest(row, left, right):
    """Give (first, last) of the longest run of blue pixels of `row`, a
    row's bytes, between `left` and `right`, or None."""
    best, start = None, None
    for x in range(left, right + 2):
        if x <= right and blue(tuple(row[x * 3:x * 3 + 3])):
            if start is None:
                start = x
        elif start is not None:
            if best is None or x - 1 - start > best[1] - best[0]:
                best = (start, x - 1)
            start = None
    return best


class Dialog:
    """One of the dialogs of Zoom's device test, as a capture shows it.

    The dialog is a window of its own with a frame of labwc's, whose colours
    frames() gives and whose title bar is as tall as the theme makes it, and
    one blue button. Its parts are measured from its white contents' top. Where the button is tells the dialogs apart: under
    the middle in the one that starts the video, whose title rows are
    empty, at the bottom right in the questions and in the notes that a
    device's test has ended, at the bottom in the middle in the summary. A
    question's button, Yes, is narrower than a note's, Next test. The
    length of a question's title tells the camera's, the speaker's and the
    microphone's apart, and those about the speaker and the microphone have
    a level bar. A capture whose parts disagree, a question not yet drawn
    whole or one under a notice of Zoom's, is named "other".
    """

    def __init__(self, image):
        """Find the dialog in `image`, or fail."""
        self.image = image
        top = bottom = None
        colours = frames()
        for y in range(image.height):
            for colour in colours:
                span = runs(image.row(y), colour, 300)
                if span is None:
                    continue
                # A rounded corner shortens the top's run, not the bottom's.
                if top is None:
                    top = y
                bottom, (self.left, self.right) = y, span
        if top is None or bottom - top < 100:
            raise Failed("the screen shows no dialog of Zoom's")
        self.top, self.bottom = top, bottom
        for body in range(top + 1, bottom):
            inside = image.row(body)[(self.left + 1) * 3:self.right * 3]
            if runs(inside, BODY, 300) is not None:
                break
        else:
            raise Failed("Zoom's dialog at %d,%d has no contents" % (self.left, self.top))
        self.body = body
        hits = {}
        for y in range(body + 3, bottom):
            run = longest(image.row(y), self.left + 1, self.right - 1)
            if run is not None and run[1] - run[0] >= 20:
                hits[y] = run
        # The button is the run of 20 or more rows of blue; the level bar
        # is a few rows only.
        rows = sorted(hits)
        groups, start = [], None
        for i, y in enumerate(rows):
            if start is None:
                start = y
            if i + 1 == len(rows) or rows[i + 1] != y + 1:
                groups.append((start, y))
                start = None
        tall = [g for g in groups if g[1] - g[0] >= 20]
        if not tall:
            raise Failed("Zoom's dialog at %d,%d has no button" % (self.left, self.top))
        first, last = tall[0]
        lefts = [hits[y][0] for y in range(first, last + 1)]
        rights = [hits[y][1] for y in range(first, last + 1)]
        self.button = ((min(lefts) + max(rights)) // 2, (first + last) // 2)
        self.width = max(rights) - min(lefts) + 1
        middle = (self.left + self.right) // 2
        if self.button[1] < self.bottom - 100:
            self.kind = "video"
        elif self.button[0] > middle + 100:
            self.kind = "yes"
        elif abs(self.button[0] - middle) < 20:
            self.kind = "end"
        else:
            self.kind = "other"
        dark = [x for y in range(body + 28, body + 58) for x in range(self.left + 1, self.right)
                if max(image.row(y)[x * 3:x * 3 + 3]) < 100]
        self.title = (max(dark) - self.left) if dark else 0
        # The level bar: BAR_ROWS rows in a row, each of 300 pixels or more
        # of its track or its blue, however full it is; its first row.
        self.bar = None
        rows = []
        for y in range(body + 163, min(body + 213, bottom)):
            row = image.row(y)
            xs = [x for x in range(self.left + 1, self.right)
                  if row[x * 3:x * 3 + 3] == bytes(TRACK) or blue(tuple(row[x * 3:x * 3 + 3]))]
            rows = rows + [(y, xs[0], xs[-1])] if len(xs) >= 300 else []
            if len(rows) == BAR_ROWS:
                self.bar = rows[0]
                break

    def name(self):
        """Name the dialog by what tells it apart, or "other" when its
        parts disagree."""
        if self.kind == "video":
            return "video" if self.title == 0 else "other"
        if self.kind != "yes":
            return self.kind
        if self.width > YES_WIDTH:
            return "next"
        if self.title <= CAMERA_TITLE:
            return "camera" if self.bar is None else "other"
        if self.bar is None:
            return "other"
        return "microphone" if self.title > MIC_TITLE else "speaker"

    def band(self):
        """Give the bytes of the dialog's contents above its level bar, which
        change only when the dialog does; its frame's round corners show
        what moves behind it."""
        end = self.bar[0] - 2 if self.bar else self.bottom
        return b"".join(self.image.row(y)[self.left * 3:(self.right + 1) * 3]
                        for y in range(self.body, end))

    def filled(self, image):
        """Give how many pixels of the level bar `image` shows blue."""
        y, left, right = self.bar
        row = image.row(y)
        return sum(1 for x in range(left, right + 1) if blue(tuple(row[x * 3:x * 3 + 3])))


class Meeting(Case):
    """The rows of machine.zoom.meeting, in their order."""

    ROWS = ("session", "join", "selfview", "level", "leave", "faults")

    def __init__(self):
        """Begin with no meeting."""
        super().__init__()
        self.dialog = None
        self.answered = []

    def dialogs(self, last=None):
        """Wait for Zoom's next dialog, one of another name than `last`,
        drawn: the same in two captures in a row. Zoom redraws nothing for
        some seconds after an answer while it opens the next device, takes
        seconds more to take a click when the guest runs slowly, and may
        cover the dialog with a notice of its own for a while; so the wait
        is for the screen, not for a time, and a capture that names no
        dialog, or names `last` again, is waited out."""
        before = None
        while True:
            self.alive()
            if MEETING not in [title for title, _ in self.desk.toplevels(0.5)]:
                raise Failed("Zoom shows no meeting whose dialogs to wait for")
            try:
                now = Dialog(self.desk.capture())
            except Failed:
                before = None
                continue
            if now.name() == "other" or (last is not None and now.name() == last.name()):
                before = None
                continue
            if before is not None and now.band() == before.band() and \
                    now.name() == before.name():
                self.dialog = now
                now.image.save("dialog-%d-%s" % (len(self.answered) + 1, now.name()))
                return now
            before = now

    def answer(self, dialog):
        """Click the button of `dialog`, and say where and when."""
        self.answered.append(dialog.name())
        say("zoom: click: %s at %d,%d at %s" % (dialog.name(), dialog.button[0],
                                                dialog.button[1], time.strftime("%H:%M:%S")))
        self.desk.click(dialog.button[0], dialog.button[1],
                        (dialog.image.width, dialog.image.height))

    def until(self, wanted, last):
        """Wait for the dialog named `wanted` after `last`, answering on the
        way the notes that a test has ended and the speaker's question,
        whose ringtone the loopback carries to the microphone. Another
        dialog fails the row."""
        while True:
            now = self.dialogs(last)
            if now.name() == wanted:
                return now
            if now.name() not in ("next", "speaker"):
                raise Failed("Zoom showed the dialog %s where %s was due; it answered %s" %
                             (now.name(), wanted, ", ".join(self.answered)))
            self.answer(now)
            last = now

    def camera_open(self):
        """Give the pids of Zoom's processes that hold the camera open."""
        holders = []
        for pid in self.zoom.scan():
            try:
                fds = os.listdir("/proc/%d/fd" % pid)
            except OSError:
                continue
            for fd in fds:
                try:
                    if os.readlink("/proc/%d/fd/%s" % (pid, fd)) == CAMERA:
                        holders.append(pid)
                        break
                except OSError:
                    continue
        return holders

    def streams(self, kind):
        """Give the uncorked streams of Zoom's in PulseAudio's list `kind`,
        `source-outputs` or `sink-inputs`, as {index: device index}."""
        found = {}
        text = as_user(["pactl", "list", kind], self.env)
        for block in re.split(r"\n(?=\S)", text):
            if not re.search(r'application\.process\.binary = "zoom"', block):
                continue
            if re.search(r"Corked: yes", block):
                continue
            index = re.search(r"#(\d+)", block)
            device = re.search(r"(?:Source|Sink): (\d+)", block)
            if index and device:
                found[int(index.group(1))] = int(device.group(1))
        return found

    def join(self):
        """Zoom joins the test meeting from its link, opened as the browser
        opens it, through the desktop's handler of zoommtg:."""
        if self.desk is None:
            raise Failed("no session to start Zoom in")
        self.log_mark = len(kernel_log())
        refused = 0
        while True:
            number = self.open_link()
            title, app = self.joined()
            if title == MEETING:
                break
            refused += 1
            say("zoom: record: join %d: Zoom showed \"%s\" at %s" %
                (refused, title, time.strftime("%H:%M:%S")))
            self.desk.capture().save("refused-%d" % refused)
            if refused == JOINS:
                raise Failed("Zoom joined no meeting in %d openings of its link; see the "
                             "captures refused-N" % JOINS)
        pid = self.zoom.main()
        if pid is None:
            raise Failed("a toplevel %s without the process %szoom" % (MEETING, OPT))
        return "meeting %s joined as \"%s\": toplevel \"%s\" of %s, pid %d, after %d refusals" % (
            number, GUEST, title, app, pid, refused)

    def open_link(self):
        """Open the link of a new test meeting as the browser does, once no
        window of an earlier refusal is left, and give its number."""
        self.desk.dismiss(REFUSED)
        while REFUSED in [title for title, _ in self.desk.toplevels(0.5)]:
            self.alive()
        number, password = meeting_link()
        link = "zoommtg://zoom.us/join?action=join&confno=%s&pwd=%s&uname=%s" % (
            number, password, urllib.parse.quote(GUEST))
        opener = spawn(["xdg-open", link], self.env)
        if opener.wait() != 0:
            raise Failed("xdg-open of the meeting's link: status %d" % opener.returncode)
        return number

    def joined(self):
        """Wait for the meeting's toplevel or Zoom's refusal, and give the
        title and the application id of the one that came."""
        while True:
            tops = self.desk.toplevels(0.5)
            for wanted in (MEETING, REFUSED):
                for title, app in tops:
                    if title == wanted:
                        return title, app
            self.zoom.scan()

    def selfview(self):
        """Zoom's video test shows the camera's frames, changing, beside
        the question whether one sees oneself.

        The test opens on Start video, unless Zoom's video has started by
        itself by the time the test shows, as it has when the guest runs
        slowly; then it opens on the camera's question."""
        if self.zoom.main() is None:
            raise Failed("Zoom is not in the meeting")
        start = self.dialogs()
        if start.name() == "video":
            self.answer(start)
            asked = self.dialogs(start)
            how = "Start video clicked"
        elif start.name() == "camera":
            asked = start
            how = "the video started by Zoom itself"
        else:
            raise Failed("Zoom's first dialog is %s, neither the one that starts the video nor "
                         "the camera's question" % start.name())
        if asked.name() != "camera":
            raise Failed("after the video started Zoom asked %s, not about the camera" %
                         asked.name())
        holders = self.camera_open()
        if not holders:
            raise Failed("no process of Zoom's holds %s open" % CAMERA)
        # The meeting's video fills the window around the dialog; its
        # strip to the dialog's left shows the self-view, which stays black
        # while Zoom still lays the window out.
        area = (max(asked.left - 330, 0), asked.top, asked.left - 10, asked.bottom)
        pixels = (area[2] - area[0] + 1) * (area[3] - area[1] + 1)
        shown = asked.image
        while shown.colours(area) < 16:
            self.alive()
            pause(0.5)
            shown = self.desk.capture()
        # Zoom may hold the camera's first frame while the stream starts,
        # for a second and more when the guest runs slowly: the captures
        # begin with the first frame after it.
        first = shown
        while shown.differing(first, area) < pixels // 4:
            self.alive()
            pause(0.5)
            shown = self.desk.capture()
        frames = [shown]
        for _ in range(2):
            pause(1.0)
            frames.append(self.desk.capture())
        frames[-1].save("selfview")
        moved = [b.differing(a, area) for a, b in zip(frames, frames[1:])]
        colours = frames[-1].colours(area)
        if min(moved) < pixels // 4 or colours < 16:
            raise Failed("the self-view's %d pixels at %d,%d changed by %s between three "
                         "captures a second apart and hold %d colours" %
                         ((pixels,) + area[:2] + (moved, colours)))
        self.answer(asked)
        return ("%s; pids %s hold %s; the self-view's %d pixels at %d,%d changed by %d and %d "
                "in two seconds and hold %d colours" %
                ((how, holders, CAMERA, pixels) + area[:2] + tuple(moved) + (colours,)))

    def level(self):
        """A voice played into the microphone, which the audio loopback
        feeds from the playback mix, fills Zoom's input level, and Zoom
        plays its recording back once the voice stops."""
        if self.answered[-1:] != ["camera"]:
            raise Failed("Zoom's video test did not end")
        path = voice()
        asked = self.until("microphone", self.dialog)
        recording = self.streams("source-outputs")
        if not recording:
            raise Failed("Zoom has no recording stream in PulseAudio")
        width = asked.bar[2] - asked.bar[1] + 1
        quiet = asked.filled(asked.image)
        # Zoom may show the question before it listens, when the guest runs
        # slowly; a voice that the source carried and Zoom did not show is
        # played again, while one that the source lost is the system's fault.
        for plays in range(1, VOICES + 1):
            most, peak = self.play(path, asked)
            if most - quiet >= width // 10:
                break
            say("zoom: record: voice %d: the source's peak %d, %d pixels of the bar blue" %
                (plays, peak, most))
            if peak < REPLAY_PEAK:
                raise Failed("%s recorded a peak of %d while the voice played" % (SOURCE, peak))
        else:
            raise Failed("the level bar's %d pixels showed %d blue while silent and at most %d "
                         "while the voice, which %s recorded, played %d times" %
                         (width, quiet, most, SOURCE, VOICES))
        before, length = self.replay()
        self.answer(asked)
        return ("recording streams %s; the level bar filled %d of its %d pixels while "
                "voice %d played, %d while silent; Zoom's replay began %d ms of the mix after "
                "the voice and lasted %d ms" % (sorted(recording), most, width, plays, quiet,
                                                before * WINDOW_MS, length * WINDOW_MS))

    def play(self, path, asked):
        """Play the voice of the file `path` while the dialog `asked` is on
        the screen. Give the most pixels its level bar showed blue, and the
        largest sample that the source Zoom records carried meanwhile."""
        heard = subprocess.Popen(["parec", "-d", SOURCE, "--rate=8000", "--channels=1",
                                  "--format=s16le", "--raw", "--client-name=zoom-probe"],
                                 env=self.env, user=UID, group=UID,
                                 extra_groups=os.getgrouplist(USER, UID), cwd=str(HOME),
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.DEVNULL, bufsize=0)
        most = 0
        try:
            # The first sample shows that the source runs before the voice does.
            data = heard.stdout.read(2)
            if not data:
                raise Failed("parec of %s gave no sample" % SOURCE)
            # OUT is the probe's alone, so pacat plays the voice from its input.
            with open(path, "rb") as played:
                player = spawn(["pacat", "--rate=48000", "--channels=2", "--format=s16le",
                                "--client-name=zoom-probe"], self.env, stdin=played)
            while player.poll() is None:
                shown = self.desk.capture()
                filled = asked.filled(shown)
                if filled > most:
                    most = filled
                    shown.save("level")
                while select.select([heard.stdout], [], [], 0)[0]:
                    more = os.read(heard.stdout.fileno(), 65536)
                    if not more:
                        raise Failed("parec of %s ended while the voice played" % SOURCE)
                    data += more
        finally:
            heard.kill()
            heard.wait()
        if player.returncode != 0:
            raise Failed("pacat of %s: status %d" % (path, player.returncode))
        return most, max(peaks(data[:len(data) // 2 * 2], 1))

    def replay(self):
        """Read the mix from the sink's monitor until Zoom's replay has
        come and gone: a window above REPLAY_PEAK, then a second of windows
        below it. Give the windows before it and its length in windows.

        pacat has drained, so Zoom alone plays now, and what the mix
        carries is its replay; in a run in QEMU it began 1.25 s after the
        voice. The mix's own samples measure the time, not the clock."""
        reader = subprocess.Popen(["parec", "-d", MONITOR, "--rate=8000", "--channels=1",
                                   "--format=s16le", "--raw", "--client-name=zoom-probe"],
                                  env=self.env, user=UID, group=UID,
                                  extra_groups=os.getgrouplist(USER, UID), cwd=str(HOME),
                                  stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL)
        size = 8000 * WINDOW_MS // 1000 * 2
        index, first, last = 0, None, None
        try:
            while first is None or index - last <= 1000 // WINDOW_MS:
                if index % 20 == 0:
                    self.alive()
                data = reader.stdout.read(size)
                if len(data) < size:
                    raise Failed("parec of %s ended after %d windows" % (MONITOR, index))
                if peaks(data, size // 2)[0] >= REPLAY_PEAK:
                    first = index if first is None else first
                    last = index
                index += 1
        finally:
            reader.kill()
            reader.wait()
        return first, last - first + 1

    def leave(self):
        """The test's summary names the camera and the sound device, and
        End test leaves the meeting: its window closes, and Zoom lets go of
        the camera and its recording stream."""
        if self.answered[-1:] != ["microphone"]:
            raise Failed("Zoom's microphone test did not end")
        summary = self.until("end", self.dialog)
        self.answer(summary)
        while MEETING in [t for t, _ in self.desk.toplevels(0.5)]:
            self.alive()
        while self.camera_open() or self.streams("source-outputs"):
            self.alive()
            pause(0.5)
        pid = self.zoom.main()
        return ("dialogs %s answered; the meeting's toplevel closed and Zoom's client, pid %d, "
                "holds neither %s nor a recording stream" % (", ".join(self.answered), pid,
                                                              CAMERA))


def main():
    """Run the case the arguments name, or start the program NAME from the menu
    of the session that runs."""
    command, args = sys.argv[1], sys.argv[2:]
    if command == "start":
        failures = Start(int(args[0]) if args else 300, etude=True).run()
    elif command == "meeting":
        failures = Meeting().run()
    elif command == "menu" and len(args) == 1:
        try:
            Desktop(environment("xfce4-panel")).start(args[0])
        except Failed as e:
            sys.exit("zoom: menu: %s" % e)
        return
    else:
        sys.exit("usage: zoom.py start [IDLE_SECONDS] | meeting | menu NAME")
    say("zoom: result: %s: %s" % (command, "pass" if failures == 0 else "fail"))
    sys.exit(0 if failures == 0 else 1)


if __name__ == "__main__":
    main()
