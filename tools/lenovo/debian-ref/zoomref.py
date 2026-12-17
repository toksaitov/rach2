#!/usr/bin/python3
"""Run zoom.py's meeting case against Zoom under Linux on the Lenovo, for
task 88-9c: the same rows, dialogs and figures as Rach2's case, with what
differs on Debian put in its place.

    zoomref.py ZOOM_PY OUT

ZOOM_PY is tests/graphics/zoom.py, OUT the directory for the evidence. Run
as root beside zoom.sh's session, which runs the Xfce session on labwc as
gfx with PulseAudio playing into the null sink `probe`, whose monitor the
remapped source `probe_mic` gives Zoom as its microphone: the silent
counterpart of the audio loopback that carries the playback mix to the
microphone on Rach2 in QEMU. Prints zoom.py's result lines.
"""
import importlib.util
import os
from pathlib import Path
import pwd
import re
import subprocess
import sys
import time
import urllib.parse

# The participant check: once Zoom has joined, before its video starts, the
# probe saves the screen as OUT/participants-joined.png and waits, at most
# HOLD_SECONDS, for a person or an agent reading it to create GO, which goes
# on, or STOP, which ends Zoom at once and so leaves the meeting. During the
# self-view row it saves OUT/participants-selfview.png and does not wait,
# so that the camera is on no longer than the test needs.
HOLD_SECONDS = 300
GO = Path("/srv/ref80/zoom/go")
STOP = Path("/srv/ref80/zoom/stop")


def load(path):
    """Import zoom.py from `path` as the module `zoom`."""
    spec = importlib.util.spec_from_file_location("zoom", path)
    module = importlib.util.module_from_spec(spec)
    sys.modules["zoom"] = module
    spec.loader.exec_module(module)
    return module


def camera():
    """Give the EasyCamera's capture node: the video4linux device named for
    it whose index is 0."""
    for node in sorted(Path("/sys/class/video4linux").glob("video*")):
        try:
            name = (node / "name").read_text().strip()
            index = (node / "index").read_text().strip()
        except OSError:
            continue
        if "EasyCamera" in name and index == "0":
            return "/dev/" + node.name
    sys.exit("zoomref: no EasyCamera among the video4linux devices")


def main():
    """Adapt zoom.py to Debian and run its meeting case."""
    if len(sys.argv) != 3:
        sys.exit("usage: zoomref.py ZOOM_PY OUT")
    zoom = load(sys.argv[1])
    user = pwd.getpwnam("gfx")
    zoom.UID, zoom.USER, zoom.HOME = user.pw_uid, "gfx", Path(user.pw_dir)
    zoom.RUNTIME = Path("/run/user/%d" % user.pw_uid)
    zoom.CONF = zoom.HOME / ".config/zoomus.conf"
    zoom.OUT = Path(sys.argv[2])
    zoom.CAMERA = camera()
    zoom.MONITOR = "probe.monitor"
    zoom.SOURCE = "probe_mic"
    zoom.GUEST = "Rach2 Linux reference"

    class Meeting(zoom.Meeting):
        """The meeting case on Debian: the session is zoom.sh's, Zoom is
        started with the link as 90-2d started it, and faults are read from
        Linux's log."""

        def session(self):
            """The Xfce session serves, as gfx."""
            self.attach()
            found = [pid for pid, uid, _, comm in zoom.processes()
                     if comm == "labwc" and uid == zoom.UID]
            if not found:
                raise zoom.Failed("no labwc of gfx's runs")
            return "xfce on labwc, compositor %d as uid %d, camera %s" % (
                found[0], zoom.UID, zoom.CAMERA)

        def join(self):
            """Zoom joins the test meeting from its link."""
            if self.desk is None:
                raise zoom.Failed("no session to start Zoom in")
            number, password = zoom.meeting_link()
            self.log_mark = len(zoom.kernel_log())
            link = "zoommtg://zoom.us/join?action=join&confno=%s&pwd=%s&uname=%s" % (
                number, password, urllib.parse.quote(zoom.GUEST))
            zoom.spawn(["/usr/bin/zoom", "--url=" + link], self.env)
            while True:
                for title, app in self.desk.toplevels(0.5):
                    if title == zoom.MEETING:
                        pid = self.zoom.main()
                        if pid is None:
                            continue
                        # Zoom draws the meeting's window a moment after
                        # it maps; the check reads it drawn.
                        zoom.pause(3.0)
                        self.participants()
                        return "meeting %s joined as \"%s\": toplevel \"%s\" of %s, pid %d" % (
                            number, zoom.GUEST, title, app, pid)
                self.zoom.scan()

        def selfview(self):
            """The self-view row, with the screen saved for the participant
            count while the camera is on."""
            try:
                return super().selfview()
            finally:
                self.desk.capture().save("participants-selfview")
                zoom.say("zoomref: participants: %s/participants-selfview.png saved at %s" %
                         (zoom.OUT, time.strftime("%H:%M:%S")))

        def participants(self):
            """Save the screen for the participant count and wait for GO or
            STOP; on STOP end Zoom's processes and fail."""
            self.desk.capture().save("participants-joined")
            zoom.say("zoomref: participants: %s/participants-joined.png saved at %s; waiting "
                     "for %s or %s" % (zoom.OUT, time.strftime("%H:%M:%S"), GO, STOP))
            for _ in range(HOLD_SECONDS * 2):
                if STOP.exists():
                    for pid in self.zoom.scan():
                        try:
                            os.kill(pid, 9)
                        except OSError:
                            pass
                    zoom.say("zoomref: participants: stopped at %s; Zoom ended" %
                             time.strftime("%H:%M:%S"))
                    raise zoom.Failed("stopped at the participant check")
                if GO.exists():
                    zoom.say("zoomref: participants: going on at %s" % time.strftime("%H:%M:%S"))
                    return
                zoom.pause(0.5)
            raise zoom.Failed("no answer at the participant check in %d s" % HOLD_SECONDS)

        def faults(self):
            """Linux logged no fault of a process of Zoom's."""
            self.zoom.scan()
            text = zoom.kernel_log()[self.log_mark:]
            hits = [line for line in text.splitlines()
                    if re.search(r"segfault at|traps:|general protection", line) and
                    any("[%d]" % pid in line for pid in self.zoom.seen)]
            if hits:
                raise zoom.Failed("Linux logged faults of Zoom's processes: %s" %
                                  "; ".join(hits[:3]))
            return "%d processes of Zoom's seen, none in Linux's fault lines" % len(self.zoom.seen)

    os.makedirs(zoom.OUT, exist_ok=True)
    failures = Meeting().run()
    zoom.say("zoom: result: meeting: %s" % ("pass" if failures == 0 else "fail"))
    for name in ("pactl list short sinks", "pactl list short sources", "pactl info"):
        done = subprocess.run(["runuser", "-u", "gfx", "--", "env",
                               "XDG_RUNTIME_DIR=%s" % zoom.RUNTIME] + name.split(),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              check=False)
        zoom.say("zoomref: %s:\n%s" % (name, done.stdout.rstrip()))
    sys.exit(0 if failures == 0 else 1)


if __name__ == "__main__":
    main()
