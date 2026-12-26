#!/usr/bin/env python3
"""check.py: use the installed system's desktop on Rach2 and judge what comes of it.

Each case boots an overlay of one disk in QEMU through run.sh, beside this
file, and works the machine as a user does, by its keyboard and pointer, and
as root over SSH where it asks what the system then holds. guest.py asks the
session's services what a program asks them. A case judges what the machine
answers, never how long it took, and sets no limit of its own: whoever runs a
stuck case ends it.

Usage: python3 -I tests/system/installed-desktop/check.py [--keep] [--patient] DISK [CASE ...]

The cases are the functions below named case_*, all by default. Each prints
`desktop: CASE: pass` or `desktop: CASE: fail: WHY`, and the status is 0 when
all passed. A failed case's directory is kept, with the console's record in
`serial.log` and the last picture of the screen in `last.png`; `--keep` keeps
the others too. Each command a case gives the machine, and each wait on its
serial line or on pictures of its screen, goes to stderr as it starts, as
`desktop: CASE: STEP`. A TERM fails the case under way with the step it was
in and ends the script with status 143; stderr then has the last lines of its
`serial.log` and what the machine says of its sessions, failed units and last
messages. `--patient`, which the suite's runner gives every such script,
changes nothing here.

DISK is the desktop's with check.nix and nix/compat/example.nix added, which
`make ARCH=x86_64 nix-desktop-check` has Nix build. Needs what run.sh needs.
"""

import math
import os
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
RUN = os.path.join(HERE, "run.sh")

# The menu's button, and the rows of the language window with its OK, in pixels
# of the 1366x768 screen; and the height of the panel along its top.
MENU = (13, 13)
PANEL = 26
LANGUAGE = {"ru_RU.UTF-8": (542, 418), "ky_KG.UTF-8": (542, 448)}
LANGUAGE_OK = (763, 515)

# What a stopped case asks its machine (`tail`): the sessions and the one in
# front of seat0, the failed units and the journal's last messages.
SEAT = ("loginctl list-sessions --no-legend; loginctl show-seat seat0 -p ActiveSession; "
        "systemctl --failed --no-legend; journalctl -b -q -n 40 -o short-monotonic --no-pager")

# The tone that the cases play: its pitch, its length in seconds and its peak;
# and the most of it that gaps of silence may take, five times the 1.05% that
# the worst of seven runs alone gave, so that a guest that stutters fails.
PITCH, SECONDS, PEAK = 440, 5, 6000
GAPS = 0.05

# The title of the save dialog in Russian, "Sokhranit kak"; a file's name with
# the three letters that only Kyrgyz has, "kyronu"; and the words that the case
# languages types on the three keyboards: abc, "privet" and "kyrgyz onu".
SAVE_AS = "\u0421\u043e\u0445\u0440\u0430\u043d\u0438\u0442\u044c \u043a\u0430\u043a"
KYRGYZ_NAME = "\u043a\u044b\u0440\u04e9\u04a3\u04af"
TYPED = ("abc \u043f\u0440\u0438\u0432\u0435\u0442 "
         "\u043a\u044b\u0440\u0433\u044b\u0437 \u04e9\u04a3\u04af")


class Failed(Exception):
    """A case met something other than what it expects."""


class Stopped(Failed):
    """The script was told to stop, as a run's bound does, before the case
    ended."""


def stop(*_):
    """End the case under way as a failure, which keeps its directory; a
    second TERM is not taken, so that the failure's record is written."""
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    raise Stopped("stopped by a signal")


class Desktop:
    """A machine of run.sh's, with its state in `work`, for the case `name`."""

    def __init__(self, work, disk, name):
        self.work = work
        self.name = name
        self.step = "none"
        self.env = dict(os.environ, RACH2_DESKTOP=work, RACH2_DESKTOP_DISK=os.path.abspath(disk),
                        RACH2_DESKTOP_MEMORY="4G")

    def say(self, step):
        """Record the step the case takes now and name it on stderr, on one
        line."""
        self.step = " ".join(step.split())
        print("desktop: %s: %s" % (self.name, self.step[:400]), file=sys.stderr, flush=True)

    def run(self, *args, stdin=None, env=None, quiet=False):
        """Run one of run.sh's commands and return what it printed; `quiet`
        leaves it unnamed, for the pictures of a wait that names itself."""
        if not quiet:
            self.say(" ".join(args))
        done = subprocess.run(["sh", RUN, *args], input=stdin or b"", stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, env=dict(self.env, **(env or {})),
                              check=False)
        said = done.stdout.decode(errors="replace").strip()
        if done.returncode:
            raise Failed("%s: status %d: %s" % (" ".join(args), done.returncode, said))
        return said

    def start(self, *words, **env):
        """Boot with extra kernel arguments and run.sh's variables."""
        self.run("start", *words, env=env)
        self.run("ssh", "cat > /run/guest.py", stdin=open(os.path.join(HERE, "guest.py"), "rb").read())
        path = os.path.join(self.work, "tone.wav")
        with wave.open(path, "wb") as tone:
            tone.setparams((2, 2, 48000, 0, "NONE", None))
            tone.writeframes(b"".join(
                struct.pack("<h", int(PEAK * math.sin(2 * math.pi * PITCH * i / 48000))) * 2
                for i in range(48000 * SECONDS)))
        with open(path, "rb") as tone:
            self.run("ssh", "cat > /run/tone.wav", stdin=tone.read())

    def root(self, line):
        """Run a line of the shell as root; it must succeed."""
        return self.run("ssh", line)

    def until(self, line):
        """Wait until a line succeeds as root."""
        self.root("until %s; do sleep 1; done" % line)

    def inside(self, line, account="test"):
        """Run a line in the session of `account`, as a program of it."""
        return self.root("systemd-run -q --user --machine=%s@ --wait --pipe --collect -- "
                         "/run/current-system/sw/bin/bash -lc %s" % (account, shlex.quote(line)))

    def proof(self, last, *script):
        """Run a script of the programs' modules, named from the tree's nix/,
        in the session of `test`; `last` must be the last line it prints."""
        tree = subprocess.run(["tar", "-C", os.path.join(REPO, "nix"), "-cf", "-", "apps", "python"],
                              stdout=subprocess.PIPE, check=True).stdout
        self.run("ssh", "mkdir -p /run/proof && tar -C /run/proof --no-same-owner -xf -", stdin=tree)
        said = self.inside("cd /run/proof && " + shlex.join(script))
        if said.splitlines()[-1:] != [last]:
            raise Failed("%s: %s" % (" ".join(script), said[-600:]))

    def guest(self, *args):
        """Run guest.py in the session of `test`."""
        return self.inside("guest-python /run/guest.py " + shlex.join(args))

    def window(self, words):
        """Wait until a window whose `APPLICATION: TITLE` has `words` is open."""
        self.inside("export WAYLAND_DISPLAY=wayland-0; until wlrctl toplevel list | grep -q %s; "
                    "do sleep 1; done" % shlex.quote(words))

    def closed(self, words):
        """Wait until no window has `words`."""
        self.inside("export WAYLAND_DISPLAY=wayland-0; while wlrctl toplevel list | grep -q %s; "
                    "do sleep 1; done" % shlex.quote(words))

    def picture(self):
        """A picture of the screen, as png reads it."""
        path = os.path.join(self.work, "screen.png")
        self.run("shot", path, quiet=True)
        return png(path)

    def changes(self, old, top, bottom, what):
        """Take pictures a second apart until one differs from the picture
        `old` between the rows top and bottom - 1 and the next is the same
        there, so that a change drawn in parts is whole; return the next.
        The wait is named as `what`."""
        self.say("pictures until " + what)
        last = None
        while True:
            new = self.picture()
            rows = new[0][top:bottom]
            if last is not None and rows == last:
                return new
            last = rows if rows != old[0][top:bottom] else None
            time.sleep(1)

    def steady(self, top, bottom, what):
        """Take pictures a second apart until two in a row are the same
        between the rows top and bottom - 1; return the second. The wait is
        named as `what`."""
        self.say("pictures until " + what)
        last = self.picture()
        while True:
            time.sleep(1)
            new = self.picture()
            if new[0][top:bottom] == last[0][top:bottom]:
                return new
            last = new

    def restored(self, old, top, bottom, what):
        """Take pictures until one is the picture `old` again between the rows
        top and bottom - 1, a second apart. The wait is named as `what`."""
        self.say("pictures until " + what)
        while self.picture()[0][top:bottom] != old[0][top:bottom]:
            time.sleep(1)

    def settled(self):
        """Wait until Xfce has started its last program, before which it
        refuses to log out."""
        self.until("pgrep -u test -f xfce4-power-manager > /dev/null")

    def logout(self):
        """Log `test` out and wait for the login window."""
        self.settled()
        self.run("app", "xfce4-session-logout", "--logout")
        self.until("systemctl is-active -q desktop-greeter && ! pgrep -u test xfce4-panel > /dev/null")

    def healthy(self):
        """No unit of the system or of `test` has failed."""
        for what, line in (("the system", "systemctl --failed --no-legend"),
                           ("the account", "systemctl --user --machine=test@ --failed --no-legend")):
            failed = self.root(line)
            if failed:
                raise Failed("failed units of %s: %s" % (what, failed))


def want(what, got, wanted):
    """Fail unless `got` is `wanted`."""
    if got != wanted:
        raise Failed("%s: got %r, want %r" % (what, got, wanted))


def heard(m, path, begin):
    """Judge the tone in what the sound card played past the byte `begin`:
    its pitch, from its waves and the samples they span less its gaps of
    silence, within a twentieth, since each stretch of sound that QEMU drops
    when the host is busy, and each gap that the guest leaves when it writes
    late, joins two waves at any phase; no less than eight tenths of its
    length loud, and no more than eleven tenths sounding; and its gaps, which
    `m` names on every run, no more than GAPS of it."""
    with open(path, "rb") as f:
        rate = struct.unpack("<I", f.read(28)[24:])[0]
        f.seek(max(44, begin - begin % 4))
        data = f.read()
    left = struct.unpack("<%dh" % (len(data) // 4 * 2), data[:len(data) // 4 * 4])[::2]
    loud = [i for i, v in enumerate(left) if abs(v) > PEAK // 10]
    if not loud:
        raise Failed("the tone was not heard")
    tone = left[loud[0]:loud[-1] + 1]
    # A gap is quiet for longer than half a wave, which the tone is only for
    # a few samples at each crossing.
    quiet = gaps = count = 0
    for v in tone:
        if abs(v) <= PEAK // 10:
            quiet += 1
            continue
        if quiet > rate // PITCH // 2:
            gaps += quiet
            count += 1
        quiet = 0
    m.say("the tone: %d gaps of silence, %.2f%% of its %.2f s" %
          (count, 100.0 * gaps / len(tone), len(tone) / rate))
    if gaps > GAPS * len(tone):
        raise Failed("gaps of silence took %.2f%% of the tone, more than %g%%" %
                     (100.0 * gaps / len(tone), 100 * GAPS))
    sounding = len(tone) - gaps
    rises = sum(1 for a, b in zip(tone, tone[1:]) if a < 0 <= b)
    if len(loud) < 0.8 * SECONDS * rate or sounding > 1.1 * SECONDS * rate:
        raise Failed("the tone sounded %.2f s, %.2f s of it loud, with gaps of %.2f s" %
                     (sounding / rate, len(loud) / rate, gaps / rate))
    pitch = rises * rate / sounding
    if abs(pitch - PITCH) > PITCH / 20:
        raise Failed("the tone's pitch is %.1f Hz, want %d" % (pitch, PITCH))


def png(path):
    """Read a picture of 8-bit RGB or RGBA pixels that is not interlaced, as
    QEMU's screendump writes it; returns its rows, each the bytes of its
    pixels, and the bytes to a pixel."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise Failed("%s: not a PNG picture" % path)
    pos, chunks, head = 8, [], None
    while pos + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[pos:pos + 8])
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", data[pos + 8:pos + 21])
        elif kind == b"IDAT":
            chunks.append(data[pos + 8:pos + 8 + size])
        pos += 12 + size
    if not head or head[2] != 8 or head[3] not in (2, 6) or head[6]:
        raise Failed("%s: a picture this reader does not take: %s" % (path, head))
    width, height, step = head[0], head[1], 3 if head[3] == 2 else 4
    stride = width * step
    raw = zlib.decompress(b"".join(chunks))
    rows, above = [], bytearray(stride)
    for y in range(height):
        kind = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        # The filters of the PNG format, by which a byte is told as its
        # difference from the byte to its left, above it, or both.
        if kind == 1:
            for i in range(step, stride):
                line[i] = (line[i] + line[i - step]) & 255
        elif kind == 2:
            line = bytearray((a + b) & 255 for a, b in zip(line, above))
        elif kind == 3:
            for i in range(stride):
                line[i] = (line[i] + ((line[i - step] if i >= step else 0) + above[i]) // 2) & 255
        elif kind == 4:
            for i in range(stride):
                a, b = (line[i - step] if i >= step else 0), above[i]
                c = above[i - step] if i >= step else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line))
        above = line
    return rows, step


def changed(old, new, top, bottom):
    """The pixels, as (x, y), in which two pictures that png read differ
    between the rows top and bottom - 1."""
    (a, step), (b, _) = old, new
    return [(x // step, y) for y in range(top, bottom) if a[y] != b[y]
            for x in range(0, len(a[y]), step) if a[y][x:x + step] != b[y][x:x + step]]


def runs(columns, gap=3):
    """Join columns that lie at most `gap` apart into runs; returns the first
    and last column of each, from the left."""
    found = []
    for x in sorted(set(columns)):
        if found and x - found[-1][1] <= gap:
            found[-1][1] = x
        else:
            found.append([x, x])
    return found


def volume_button(m):
    """Find the panel's volume button by its icon, which shows whether the
    sink is muted: the one run of the panel's columns, its parts less than
    half a button apart, that changes when the sink is muted and changes back
    when it is not. The clock's minute, which may turn meanwhile, changes its
    own columns once, not twice; a probe that finds other than one run is
    made again, three times at most. Returns the run's middle once the
    plugin's notices of the two changes have left the screen below the panel
    as it was."""
    for _ in range(3):
        before = m.picture()
        bottom = len(before[0])
        m.inside("wpctl set-mute @DEFAULT_AUDIO_SINK@ 1")
        muted = m.changes(before, 0, PANEL, "the panel shows the sink muted")
        m.inside("wpctl set-mute @DEFAULT_AUDIO_SINK@ 0")
        after = m.changes(muted, 0, PANEL, "the panel shows the sink unmuted")
        found = runs({x for x, _ in changed(before, muted, 0, PANEL)} &
                     {x for x, _ in changed(muted, after, 0, PANEL)}, PANEL // 2)
        m.restored(before, PANEL, bottom, "the notices of the mute leave the screen")
        if len(found) == 1:
            return (found[0][0] + found[0][1]) // 2, PANEL // 2
        m.say("the sink's mute changed the panel's columns %s" % found)
    raise Failed("no one place of the panel shows the sink's mute: %s" % found)


def slider_middle(m, menu):
    """Find in the volume's menu, whose picture `menu` shows the sink at
    volume 1, the place of its slider's knob for 0.5: the middle of the
    longest run of columns below the panel that changes when the volume goes
    to 0, which spans the knob at 0 and at 1. Leaves the volume at 0."""
    m.inside("wpctl set-volume @DEFAULT_AUDIO_SINK@ 0")
    silent = m.changes(menu, PANEL, len(menu[0]), "the menu shows the volume at 0")
    moved = changed(menu, silent, PANEL, len(menu[0]))
    first, last = max(runs(x for x, _ in moved), key=lambda r: r[1] - r[0])
    rows = [y for x, y in moved if first <= x <= last]
    return (first + last) // 2, (min(rows) + max(rows)) // 2


def case_session(m):
    """An account logs in, keeps a secret, logs out and logs in again."""
    m.start()
    want("the system", m.root("systemctl is-system-running"), "running")
    m.run("login")
    m.guest("dark")
    m.guest("keep", "from the first login")
    want("the secret", m.guest("kept"), "from the first login")
    m.settled()
    m.healthy()
    m.logout()
    m.run("login")
    want("the secret after a second login", m.guest("kept"), "from the first login")
    m.healthy()


def case_sound(m):
    """A program plays through PipeWire, the panel's slider sets its volume,
    and another program records."""
    m.start()
    m.run("login")
    m.inside("until wpctl inspect @DEFAULT_AUDIO_SINK@ | grep -q rach2-output; do sleep 1; done")
    sound = os.path.join(m.work, "sound.wav")
    begin = os.path.getsize(sound)
    m.inside("pw-play /run/tone.wav")
    # WirePlumber closes the device after a silence, which the file then has.
    m.until("! ls -l /proc/[0-9]*/fd 2> /dev/null | grep -q /dev/dsp")
    heard(m, sound, begin)
    m.settled()
    # The panel's items move with what it holds, so the button and the
    # slider are found by what they show, not by fixed places.
    button = volume_button(m)
    closed = m.picture()
    m.run("click", *map(str, button))
    m.changes(closed, PANEL, len(closed[0]), "the volume's menu opens")
    # The button shows its tooltip over the menu when the volume changes
    # under the pointer.
    m.run("move", "683", "384")
    menu = m.steady(PANEL, len(closed[0]), "the menu holds still")
    m.run("click", *map(str, slider_middle(m, menu)))
    volume = float(m.inside("until ! wpctl get-volume @DEFAULT_AUDIO_SINK@ | "
                            "grep -qx 'Volume: 0.00'; do sleep 1; done; "
                            "wpctl get-volume @DEFAULT_AUDIO_SINK@").split()[1])
    if not 0.4 < volume < 0.6:
        raise Failed("the slider's middle set the volume to %.2f" % volume)
    m.run("stop")
    m.run("start", env={"RACH2_DESKTOP_SOUND": "none"})
    m.run("login")
    # It ends once it has two seconds, with status 1 as after every recording.
    m.inside("pw-record -n 96000 ~/recorded.wav; true")
    size = int(m.root("stat -c %s /home/test/recorded.wav"))
    if size < 96000 * 4:
        raise Failed("the recording has %d bytes" % size)


def case_programs(m):
    """Programs reach files and settings through the portals, and other
    distributions' programs run unchanged."""
    m.start()
    m.run("login")
    m.guest("documents")
    m.guest("dark")
    m.inside("echo picked > ~/pick.txt")
    chooser = subprocess.Popen(
        ["sh", RUN, "ssh", "systemd-run -q --user --machine=test@ --wait --pipe --collect -- "
         "/run/current-system/sw/bin/bash -lc "
         "'guest-python /run/guest.py choose /home/test/pick.txt'"],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=m.env)
    m.window("Installed desktop")
    m.run("type", "/home/test/pick.txt")
    m.root("sleep 1")
    m.run("keys", "ret")
    said = chooser.communicate()[0].decode(errors="replace").strip()
    if chooser.returncode:
        raise Failed("the file chooser: " + said)

    m.settled()
    m.run("click", *map(str, MENU))
    m.root("sleep 2")
    m.run("type", "debian")
    m.root("sleep 2")
    m.run("keys", "ret")
    m.window("XTerm")
    if "xterm_398-1_amd64.deb/usr/bin/xterm" not in m.root("pgrep -af xterm"):
        raise Failed("the window is not Debian's xterm")
    if "llvmpipe" not in m.inside("debian-eglinfo32 -B 2> /dev/null; true"):
        raise Failed("Debian's 32-bit eglinfo found no renderer")


def case_java(m):
    """Java 8 and Java 25 each compile, run and debug a program, and read a
    loopback stream through available() as JetBrains rd does."""
    m.start()
    m.run("login")
    for version, name in (("8", "1.8"), ("25", "25")):
        m.proof("java-proof: %s: compile, run and debug passed" % name,
                "with-java" + version, "python3", "apps/java/prove.py", name)


def case_toolchains(m):
    """The projects of IDEA, Rider and CLion build and run twice, the second
    time after an edit."""
    m.start()
    m.run("login")
    for kind in ("idea", "rider", "clion"):
        m.proof("ide-proof: %s builds and runs both revisions" % kind,
                "sh", "apps/jetbrains/prove-toolchains.sh", kind)


def case_pip(m):
    """pip installs, upgrades and removes wheels in an environment of the
    user's own, one of them from PyPI."""
    m.start()
    m.run("login")
    m.proof("pip-proof: interpreter, file and index wheels, upgrade, removal and "
            "recreation passed", "sh", "python/prove.sh")


def case_blender(m):
    """Blender saves a scene, opens it again and renders the same picture."""
    m.start()
    m.run("login")
    m.proof("blender-proof: save, reopen and cpu render passed", "sh", "apps/blender/prove.sh")


def case_appimage(m):
    """Prism's AppImage mounts itself by FUSE for an ordinary user, and the
    mount goes with it."""
    m.start()
    m.run("login")
    m.proof("prism-proof: mounted, unmounted and ran the appimage",
            "sh", "apps/prism/prove.sh", "appimage")


def case_languages(m):
    """A user picks Kyrgyz and Russian for the menus and types on the three
    keyboards, into a file of a Kyrgyz name."""
    m.start()
    m.run("login")
    m.settled()
    for language, order in (("ky_KG.UTF-8", "ky:ru"), ("ru_RU.UTF-8", "ru")):
        m.run("app", "rach2-language")
        m.window("Language")
        m.root("sleep 1")
        m.run("click", *map(str, LANGUAGE[language]))
        m.run("click", *map(str, LANGUAGE_OK))
        m.until("busctl get-property org.freedesktop.Accounts "
                "/org/freedesktop/Accounts/User1000 org.freedesktop.Accounts.User Language | "
                "grep -q %s" % language)
        m.run("keys", "ret")
        m.logout()
        m.run("login")
        has = m.root("tr '\\0' '\\n' < /proc/$(pgrep -u test xfce4-panel | head -n 1)/environ | "
                     "grep '^LANG' | sort")
        want("the session's language", has.split(), ["LANG=" + language, "LANGUAGE=" + order])
        m.settled()

    m.run("app", "mousepad")
    m.window("Mousepad")
    m.run("type", "abc ")
    m.run("keys", "alt+shift")
    m.run("type", "ghbdtn ")
    m.run("keys", "alt+shift")
    m.run("type", "rshusp ")
    m.run("keys", "minus", "equal", "backslash", "ctrl+s")
    # The dialog is named in Russian, as the menus now are.
    m.window(SAVE_AS)
    m.run("keys", "ctrl+a")
    m.run("type", "rsh")
    m.run("keys", "minus", "equal", "backslash")
    # The dialog can ignore an Enter that comes 10 ms after the name.
    m.root("sleep 1")
    m.run("keys", "ret")
    m.closed(SAVE_AS)
    want("the file", m.root("cat /home/test/" + KYRGYZ_NAME), TYPED)


def case_full(m):
    """The session shows a notice of a full volume until there is room, and a
    text saved over its file there leaves the file as it was, and is written
    once there is room."""
    m.start()
    m.run("login")
    m.settled()
    # The session's own watch, of /data.
    m.until("pgrep -u test -xf rach2-disk-notice > /dev/null")
    # A file whose group its user may not give is written in its place.
    m.root("mkdir /home/test/full && mount -t tmpfs -o size=1M tmpfs /home/test/full && "
           "cd /home/test/full && echo before > note.txt && chown -R test:users . && "
           "{ dd if=/dev/zero of=rest bs=4k 2> /dev/null; [ -s rest ]; }")
    # A second watch, of this volume, takes the place of the session's.
    empty = m.steady(PANEL, None, "the desktop holds still")
    m.run("app", "rach2-disk-notice", "/home/test/full")
    m.changes(empty, PANEL, None, "the notice of the full volume")
    want("the watches", m.root("pgrep -u test -af '^rach2-disk-notice' | cut -d' ' -f2-"),
         "rach2-disk-notice /home/test/full")
    m.root("mv /home/test/full/rest /run/rest")
    m.restored(empty, PANEL, None, "the notice leaves the screen")
    m.root("mv /run/rest /home/test/full/rest; [ -s /home/test/full/rest ]")
    m.changes(empty, PANEL, None, "the notice of the volume that is full again")
    m.run("app", "mousepad", "/home/test/full/note.txt")
    m.window("note.txt")
    m.run("type", "after ")
    m.run("keys", "ctrl+s")
    # The message's window has the program's name alone for its title.
    m.window(": Mousepad$")
    want("the file and its neighbours after the save that failed",
         m.root("cd /home/test/full && cat note.txt && ls -A"), "before\nnote.txt\nrest")
    m.root("rm /home/test/full/rest")
    m.run("keys", "esc")
    m.closed(": Mousepad$")
    m.run("keys", "ctrl+s")
    m.until("grep -qx 'after before' /home/test/full/note.txt")


def case_accounts(m):
    """Two accounts have a session each; the devices and the keys are the one
    in front's, and the login window leads back to a session behind it."""
    front = ("test \"$(loginctl show-session \"$(loginctl show-seat seat0 -p ActiveSession "
             "--value)\" -p Name --value)\" = %s")

    def owner(who):
        """A line that succeeds when `who` is the one account with read and
        write on the sound device and on the graphics card, each read apart;
        one whose ACL cannot be read ends the wait with status 3."""
        line = "{ dsp=$(getfacl -cp /dev/dsp) && card=$(getfacl -cp /dev/dri/card0) || exit 3; }"
        for acl in ("$dsp", "$card"):
            line += (" && [ \"$(printf '%%s\\n' \"%s\" | sed -n 's/^user:\\(..*\\):rw-$/\\1/p')\""
                     " = %s ]" % (acl, who))
        return line

    m.start()
    m.run("login")
    m.settled()
    m.root("systemctl start desktop-session@desktop")
    m.until("pgrep -u desktop xfce4-panel > /dev/null")
    m.until(front % "desktop")
    m.until(owner("desktop"))
    m.root("loginctl activate \"$(loginctl --no-legend list-sessions | "
           "awk '$3 == \"test\" && $4 == \"seat0\" { print $1 }')\"")
    m.until(front % "test")
    m.until(owner("test"))
    m.run("app", "mousepad", "/home/test/front.txt")
    m.window("Mousepad")
    m.run("type", "in front")
    m.run("keys", "ctrl+s")
    m.until("grep -qs 'in front' /home/test/front.txt")

    m.root("systemctl stop desktop-session@desktop")
    m.until("systemctl is-active -q desktop-greeter")
    m.until(front % "greeter")
    m.run("login")
    m.until(front % "test")
    m.window("Mousepad")
    m.healthy()


def case_recovery(m):
    """A refused password and a session that fails lead back to the window,
    and the next login works."""
    m.start()
    # A window that has just come up can miss the first keys.
    while m.root("journalctl -b -q -o cat | grep -c 'rach2-login: denied: test'; true") == "0":
        for field, text in (("365", "test"), ("413", "wrong")):
            m.run("click", "683", field)
            m.run("keys", "ctrl+a")
            m.run("type", text)
        m.run("keys", "ret")
        m.root("sleep 5")
    want("failed units", m.root("systemctl --failed --no-legend"), "")

    # The launcher cannot copy labwc's defaults into a file. run.sh's login
    # tries five times, which would pass the limit on the window's starts if
    # those after a session counted.
    m.root("install -d -o test -g users /home/test/.config /home/test/.config/xfce4 && "
           "touch /home/test/.config/xfce4/labwc")
    try:
        m.run("login")
    except Failed:
        pass
    else:
        raise Failed("the session started without its compositor")
    m.until("journalctl -b -q -o cat -u desktop-session@test | grep -q 'Failed with result'")
    m.until("systemctl is-active -q desktop-greeter")
    m.root("unlink /home/test/.config/xfce4/labwc")
    m.run("login")
    m.settled()

    m.root("pkill -KILL -u test -x labwc")
    m.until("systemctl is-active -q desktop-greeter")
    m.run("login")
    m.settled()


def test_ssh(m, line):
    """Run a line of the shell as `test` over SSH, with its key, and return
    its status and what it printed."""
    key = os.path.join(m.work, "test-key")
    shutil.copyfile(os.path.join(REPO, "krffs/rach2_test_ed25519"), key)
    os.chmod(key, 0o600)
    with open(os.path.join(m.work, "port"), encoding="ascii") as f:
        port = f.read().strip()
    done = subprocess.run(
        ["ssh", "-F", "/dev/null", "-i", key, "-p", port, "-o", "IdentitiesOnly=yes", "-o",
         "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
         "-o", "LogLevel=ERROR", "test@127.0.0.1", line],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    return done.returncode, done.stdout.decode(errors="replace").strip()


class Console:
    """The login on the machine's serial line. A thread reads the line all the
    time, since the machine waits for a reader that stops."""

    def __init__(self, m):
        # The socket is named from a descriptor of its directory, since its
        # whole path may be too long for one.
        here = os.open(m.work, os.O_RDONLY)
        self.line = socket.socket(socket.AF_UNIX)
        self.line.connect("/proc/self/fd/%d/serial" % here)
        os.close(here)
        self.m = m
        self.text = ""
        self.ended = False
        self.more = threading.Condition()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        """Take what the machine writes until it ends."""
        while not self.ended:
            try:
                got = self.line.recv(65536)
            except OSError:
                got = b""
            with self.more:
                self.text += got.decode(errors="replace").replace("\r", "")
                self.ended = not got
                self.more.notify()

    def expect(self, pattern):
        """Wait for a regular expression past what was matched before."""
        self.m.say("console: expect %s" % pattern)
        with self.more:
            while not (found := re.search(pattern, self.text)):
                if self.ended:
                    raise Failed("the machine ended before '%s'" % pattern)
                self.more.wait()
            self.text = self.text[found.end():]

    def login(self, name, stay=False):
        """Log in with the account's development password and say who it is,
        then log out unless `stay`."""
        self.line.sendall(b"\n")
        self.expect("login: ")
        self.line.sendall(name.encode() + b"\n")
        self.expect("assword: ")
        with open(os.path.join(REPO, "krffs/rach2_%s_password" % (
                "demo" if name == "root" else name)), "rb") as f:
            self.line.sendall(f.read().strip() + b"\n")
        self.expect(r"\]" + ("#" if name == "root" else r"\$"))
        self.line.sendall(b"echo I am $(id -un).\n")
        self.expect(r"I am %s\." % name)
        if not stay:
            self.logout()

    def logout(self):
        """End the shell of the login."""
        self.line.sendall(b"exit\n")


def case_console(m):
    """A boot that asks for the console has it and no login window, and both
    development accounts log in there and over SSH."""
    m.start("rach2.desktop=console")
    want("the window", m.root("systemctl is-active desktop-greeter; true"), "inactive")
    want("the system", m.root("systemctl is-system-running"), "running")
    console = Console(m)
    console.login("root")
    console.login("test")
    want("test over SSH", test_ssh(m, "id -un"), (0, "test"))


def case_line(m):
    """A login on the serial line, which logind puts on seat0, leaves the
    screen, the keys and the pointer to the login window and to a desktop, as
    a login over SSH does, and they stay with them when it ends."""
    front = ("[ \"$(loginctl show-session \"$(loginctl show-seat seat0 -P ActiveSession)\" "
             "-P Id)\" = %s ]")
    on_line = ("loginctl list-sessions --no-legend | "
               "awk '$3 == \"%s\" && $7 == \"console\" { print $1 }'")
    m.start()
    window = m.root("loginctl show-seat seat0 -P ActiveSession")
    console = Console(m)
    console.login("root", stay=True)
    want("the seat of root's login on the line", m.root("loginctl show-session $(%s) -P Seat" %
                                                        (on_line % "root")), "seat0")
    m.until(front % window)
    # The window takes the name and the password.
    m.run("login")
    desktop = m.root("loginctl show-seat seat0 -P ActiveSession")
    console.logout()

    console.login("test", stay=True)
    m.until(front % desktop)
    want("test over SSH", test_ssh(m, "loginctl show-session \"$XDG_SESSION_ID\" -P Seat; id -un"),
         (0, "test"))
    m.until(front % desktop)
    m.settled()
    m.run("app", "mousepad", "/home/test/line.txt")
    m.window("Mousepad")
    m.run("type", "beside the line")
    m.run("keys", "ctrl+s")
    m.until("grep -qs 'beside the line' /home/test/line.txt")

    # A text session put in front gives the seat back at once, and the
    # desktop keeps it when the line's login ends.
    m.root("loginctl activate $(%s)" % (on_line % "test"))
    m.until(front % desktop)
    console.logout()
    m.until("case $(loginctl show-session $(%s) -P State) in online | active) false;; esac" %
            (on_line % "test"))
    m.until(front % desktop)
    m.run("type", " and after it")
    m.run("keys", "ctrl+s")
    m.until("grep -qs 'beside the line and after it' /home/test/line.txt")
    m.healthy()


def case_bare(m):
    """With no graphics, sound, keyboard or pointer the window fails, the rest
    of the system runs and the console logs in."""
    m.start(RACH2_DESKTOP_SEAT="none")
    m.until("systemctl is-failed -q desktop-greeter")
    want("the failed units", m.root("systemctl --failed --plain --no-legend | cut -d ' ' -f 1"),
         "desktop-greeter.service")
    Console(m).login("root")


def tail(m):
    """Print on stderr the last lines of the console's record, and what the
    running machine says of its sessions, failed units and last messages,
    which a runner that stops the script and removes its scratch would
    otherwise lose. The machine has three seconds, since the stop gives the
    script little more. stdout is left to the verdict, whose line a runner
    reads last."""
    try:
        with open(os.path.join(m.work, "serial.log"), encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()[-60:]
    except OSError as e:
        lines = ["no record: %s" % e]
    try:
        said = subprocess.run(["sh", RUN, "ssh", SEAT], env=m.env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=3,
                              check=False).stdout.decode(errors="replace")
    except subprocess.TimeoutExpired:
        said = "no answer within 3 s"
    for line in lines:
        print("desktop: serial: %s" % line, file=sys.stderr)
    for line in said.splitlines():
        print("desktop: machine: %s" % line, file=sys.stderr)
    sys.stderr.flush()


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    args = [a for a in args if a not in ("--keep", "--patient")]
    if not args or [a for a in args[1:] if a not in cases]:
        print("usage: check.py [--keep] [--patient] DISK [CASE ...]", file=sys.stderr)
        return 2
    if not os.path.exists(args[0]):
        print("desktop: %s: not built" % args[0], file=sys.stderr)
        return 2
    signal.signal(signal.SIGTERM, stop)
    status = 0
    scratch = os.environ.get("TMPDIR") or os.path.join(REPO, "build/tmp")
    os.makedirs(scratch, exist_ok=True)
    for name in args[1:] or cases:
        work = tempfile.mkdtemp(prefix="rach2-desktop.", dir=scratch)
        m = Desktop(work, args[0], name)
        why = None
        try:
            cases[name](m)
        except Failed as e:
            why = str(e) if not isinstance(e, Stopped) else "%s in: %s" % (e, m.step[:300])
            if isinstance(e, Stopped):
                tail(m)
            subprocess.run(["sh", RUN, "shot", os.path.join(work, "last.png")], env=m.env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False)
        except Exception:
            why = "an error of this program"
            print("desktop: %s: %s (%s)" % (name, why, work), flush=True)
            raise
        finally:
            # The overlay goes with the case, so the machine needs no shutdown.
            try:
                with open(os.path.join(work, "pid"), encoding="ascii") as f:
                    os.kill(int(f.read()), signal.SIGKILL)
            except (OSError, ValueError):
                pass
            if not why and not keep:
                shutil.rmtree(work)
        if why:
            status = 1
            print("desktop: %s: fail: %s (%s)" % (name, why, work), flush=True)
            if why.startswith("stopped by a signal"):
                return 143
        else:
            print("desktop: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
