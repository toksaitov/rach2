#!/bin/sh
# zoom.sh: Zoom in the Xfce session on the Lenovo, as the native cases
# zoom/* of gpu.cases check it on the release's trial boot: the rows of the
# zoom suite's cases machine.zoom.start and machine.zoom.meeting, run by
# that suite's probe on the machine's own panel, keyboard, camera and GPU.
#
#   zoom.sh start
#   zoom.sh meeting
#
# Run as root by etude-guest in the case's workspace, which holds xfce.sh,
# deskprobe.py and frame.py, and tests/graphics/zoom.py and camera.py, on a
# root built with the apps layer (GNU_APPS=all). zoom.py acts on the
# session as a person at the machine does: keys through the keyboard's
# event device, the pointer through wlr-virtual-pointer, the screen through
# wlr-screencopy. The script points its camera at the Lenovo EasyCamera,
# which camera.py finds by its QUERYCAP names and USB parent, and runs:
#
#   start    the session; Zoom started from the Whisker menu maps
#            `Zoom Workplace`; PulseAudio lists it; the session bus and the
#            system bus each have a connection of Zoom's; 5 minutes later a
#            click on the sign-in window's Settings button opens Zoom's
#            settings; their page Video & effects shows the camera's
#            preview, changing; uid 1001 owns ~/.config/zoomus.conf, and a
#            setting changed there survives a second session; the kernel
#            logged no fault of Zoom's processes
#   meeting  the session; Zoom joins its public test meeting,
#            https://zoom.us/test, with no account, from the link that page
#            gives; its device test shows the camera's self-view, changing;
#            a voice played into the microphone fills Zoom's input level and
#            Zoom plays it back; End test leaves the meeting and Zoom lets go
#            of the camera and its recording stream; no fault of Zoom's
#
# Zoom under Linux on this machine passed the same rows (88-9c,
# dev-log/88-desktops/88-9.md), with the same probe and thresholds. The test
# meeting allows no sharing, so the share, Zoom's share statistics and the
# buffer type Zoom takes from PipeWire are not checked here; they need a
# meeting whose host allows a share.
#
# The meeting is joined only by the machine itself, as Linux's was: once
# Zoom has joined, before its video starts, the case saves the screen as
# /run/rach2-zoom/participants-joined.png and waits, a minute at most, for
# the person or agent running the step to read the meeting's participant
# count and create /run/rach2-zoom/go, which goes on, or stop. Stop, no
# answer in that minute or a join that fails ends Zoom at once, which leaves
# the meeting, and the rows that turn the camera on, selfview, level and
# leave, then fail without running; during the self-view it saves
# participants-selfview.png there and does not wait, so that the camera is
# on no longer than the test needs. The directory goes on every exit.
# Whatever a row waits for, every process of Zoom's in the case's session is
# ended 300 s after the join, which leaves the meeting. The limit only ends a
# stuck run: Linux's run took 40 s from join to leave.
#
# The meeting is silent, as Linux's was: the script loads into the session's
# PulseAudio a null sink, `probe`, and its monitor remapped as the source
# `probe_mic`, makes them the defaults, so that Zoom's ringtone, its replay
# and the probe's voice go into the sink and reach Zoom as its microphone,
# and puts back the defaults and unloads both on every exit. The camera is
# live in both checks and sees the room, so the probe writes its captures
# 0600 in `captures`, a directory of the workspace that only root reaches,
# and the captures that can hold its picture are deleted on every exit,
# every capture of the meeting's and the preview's of start's; a step that
# runs either case is announced ten minutes before, as the machine skill
# says. The case refuses to start while any process of /opt/zoom runs. It
# saves the desktop user's ~/.config/zoomus.conf before Zoom starts and puts
# it back on every exit, ends the processes of /opt/zoom that run as the
# desktop user, every one of which its own session started, removes what
# Zoom made in a home that had none of it, ~/.zoom and ~/.cache/zoom, and
# leaves the session as it found it. Every file of the home it reads, writes
# or removes as the desktop user, since that user controls the paths. The
# probe prints `zoom: result: ROW: ...` for each row that held and `zoom:
# failed: ROW: ...` for each that did not; the last line is `zoom: result:
# CHECK: pass` or `fail: why`, and the status 0 on a pass.
set -eu

check=${1:-}
tag=zoom
conf_state='' made='' modules='' found_sink='' found_source=''
# 1 once the case's own session runs, which xfce_start starts only when no
# process of the desktop user is left, so that every process of Zoom's that
# runs as the desktop user is of that session.
owns=0
# The participant check's directory, which only root reaches, and how long
# the meeting waits there for an answer.
held=/run/rach2-zoom hold=60

fail()
{
    echo "zoom: result: $check: fail: $*"
    exit 1
}

# zoom_pids [UID]: the pids of the processes whose program is under
# /opt/zoom, of every user, or of the user UID alone.
zoom_pids()
{
    for exe in /proc/[0-9]*/exe; do
        pid=${exe#/proc/}
        pid=${pid%/exe}
        case $(readlink "$exe" 2> /dev/null) in
            /opt/zoom/*)
                if [ -z "${1:-}" ] || [ "$(stat -c %u "/proc/$pid" 2> /dev/null)" = "$1" ]; then
                    echo "$pid"
                fi
                ;;
        esac
    done
}

# probe_unload: put back the default sink and source found and unload the
# modules probe_load loaded, while the session's PulseAudio runs.
probe_unload()
{
    [ -n "$modules" ] || return 0
    [ -z "$found_sink" ] || as_session pactl set-default-sink "$found_sink" || :
    [ -z "$found_source" ] || as_session pactl set-default-source "$found_source" || :
    for module in $modules; do
        as_session pactl unload-module "$module" || :
    done
    modules=''
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    if [ "$owns" = 1 ]; then
        # shellcheck disable=SC2046 # process ids
        end_pids $(zoom_pids "$uid") || echo "zoom: cleanup: a process of /opt/zoom is left" >&2
    fi
    probe_unload
    session_restore || echo "zoom: session: not left as it was found" >&2
    case $check in
        meeting) rm -f "$captures"/*.png; rm -rf "$held" ;;
        start) rm -f "$captures"/preview-*.png ;;
    esac
    case $conf_state in
        kept) as_user cp -p "$found/zoomus.conf" "$conf" ;;
        absent) as_user rm -f "$conf" ;;
        *) true ;;
    esac || echo "zoom: cleanup: $conf not put back" >&2
    for path in $made; do
        as_user rm -rf "$path" || echo "zoom: cleanup: $path not removed" >&2
    done
}

# shellcheck source=tests/native/xfce.sh
. ./xfce.sh
# The probe's captures, and the desktop user's settings file as found.
captures=$here/captures found=$here/found
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# keep_found: record the desktop user's settings file, so that cleanup puts
# it back, and what of Zoom's the home lacks, so that cleanup removes it; the
# copy is the user's, in a directory of the workspace that only the user
# reaches.
keep_found()
{
    home=$(getent passwd "$desk" | cut -d : -f 6)
    [ -d "$home" ] || fail "no home of $desk"
    conf=$home/.config/zoomus.conf
    for path in "$home/.zoom" "$home/.cache/zoom"; do
        as_user test -e "$path" || made="$made $path"
    done
    rm -rf "$found"
    install -d -o "$desk" -m 0700 "$found"
    if as_user test -e "$conf"; then
        as_user cp -p "$conf" "$found/zoomus.conf" || fail "$conf could not be kept"
        conf_state=kept
    else
        conf_state=absent
    fi
}

pulse_up() { [ -S "/run/user/$uid/pulse/native" ] && as_session pactl info > /dev/null 2>&1; }

# probe_load: the null sink `probe` and the source `probe_mic`, its monitor
# remapped, as the session's defaults.
probe_load()
{
    found_sink=$(as_session pactl get-default-sink) || fail "PulseAudio gave no default sink"
    found_source=$(as_session pactl get-default-source) || fail "PulseAudio gave no default source"
    module=$(as_session pactl load-module module-null-sink sink_name=probe \
        sink_properties=device.description=Probe) || fail "PulseAudio did not load the null sink"
    modules=$module
    module=$(as_session pactl load-module module-remap-source master=probe.monitor \
        source_name=probe_mic source_properties=device.description=Probe_microphone) ||
        fail "PulseAudio did not load the remapped source"
    modules="$module $modules"
    as_session pactl set-default-sink probe || fail "PulseAudio did not take probe as its sink"
    as_session pactl set-default-source probe_mic || fail "PulseAudio did not take probe_mic as its source"
    echo "zoom: sound: sink probe and source probe_mic in place of $found_sink and $found_source"
}

# The probe of the zoom suite, with the Lenovo's camera, the null sink's
# monitor, and its evidence in `captures`.
runner='
import importlib.util
import os
from pathlib import Path
import sys
import threading
import time


def load(name):
    spec = importlib.util.spec_from_file_location(name, name + ".py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


check, out, held, hold = sys.argv[1], sys.argv[2], Path(sys.argv[3]), int(sys.argv[4])
zoom, camera = load("zoom"), load("camera")
try:
    zoom.CAMERA = camera.find_camera("lenovo")[0]
except (OSError, ValueError) as error:
    sys.exit("zoom: camera: %s" % error)
zoom.say("zoom: camera: %s" % zoom.CAMERA)
zoom.OUT = Path(out)
zoom.MONITOR = "probe.monitor"
zoom.GUEST = "Rach2 Lenovo"


class Meeting(zoom.Meeting):
    """The meeting with the participant check: after the join, before the
    video starts, a capture for the count and a hold for GO or STOP; during
    the self-view a capture and no hold. Only a GO lets the rows that turn
    the camera on run: a join or a hold that fails, STOP or no answer, ends
    Zoom, and selfview, level and leave then fail without running."""

    answered = False

    def end(self):
        """End every process of Zoom in the session, which leaves the
        meeting, and give the pids ended."""
        killed = []
        for pid in self.zoom.scan():
            try:
                os.kill(pid, 9)
                killed.append(pid)
            except OSError:
                pass
        return killed

    def checked(self):
        """Refuse a row that would turn the camera on unless the
        participant check was answered GO."""
        if not self.answered:
            raise zoom.Failed("not run: the participant check was not answered go")

    def save(self, name):
        image = self.desk.capture()
        old, zoom.OUT = zoom.OUT, held
        try:
            image.save(name)
        finally:
            zoom.OUT = old
        zoom.say("zoom: participants: %s/%s.png saved at %s" %
                 (held, name, time.strftime("%H:%M:%S")))

    def join(self):
        try:
            joined = self.hold(super().join())
        except zoom.Failed:
            zoom.say("zoom: participants: no go at %s; Zoom ended: pids %s" %
                     (time.strftime("%H:%M:%S"), self.end()))
            raise
        self.answered = True
        return joined

    def hold(self, joined):
        """Start the 300 s limit, save the screen for the participant count
        and wait for GO, which gives JOINED back, or STOP or no answer,
        which fail."""
        limit = threading.Timer(300, self.limit)
        limit.daemon = True
        limit.start()
        zoom.pause(3.0)
        self.save("participants-joined")
        zoom.say("zoom: participants: waiting at most %d s for %s/go or %s/stop" %
                 (hold, held, held))
        for _ in range(hold * 2):
            if (held / "stop").exists():
                raise zoom.Failed("stopped at the participant check")
            if (held / "go").exists():
                zoom.say("zoom: participants: going on at %s" % time.strftime("%H:%M:%S"))
                return joined
            zoom.pause(0.5)
        raise zoom.Failed("no answer at the participant check in %d s" % hold)

    def limit(self):
        """End every process of Zoom in the session 300 s after the join,
        whatever a row waits for, so that a stuck run does not keep the
        camera on."""
        zoom.say("zoom: limit: 300 s after the join, at %s, Zoom ended: pids %s" %
                 (time.strftime("%H:%M:%S"), self.end()))

    def selfview(self):
        self.checked()
        try:
            return super().selfview()
        finally:
            self.save("participants-selfview")

    def level(self):
        self.checked()
        return super().level()

    def leave(self):
        self.checked()
        return super().leave()


failures = (zoom.Start(300) if check == "start" else Meeting()).run()
zoom.say("zoom: result: %s: %s" % (check, "pass" if failures == 0 else "fail"))
sys.exit(0 if failures == 0 else 1)
'

case $check in
    start | meeting) [ $# -eq 1 ] || check='' ;;
    *) check='' ;;
esac
[ -n "$check" ] || {
    echo "usage: zoom.sh start|meeting" >&2
    exit 2
}
desk_init
for f in zoom.py camera.py; do
    [ -r "$f" ] || fail "no $f in the workspace"
done
[ -x /opt/zoom/zoom ] || fail "no /opt/zoom/zoom: the root was built without the apps layer"
echo "zoom: version: $(cat /opt/zoom/version.txt 2> /dev/null)"
[ -z "$(zoom_pids)" ] || fail "a process of /opt/zoom runs before the case"
rm -rf "$captures"
mkdir -m 0700 "$captures"
keep_found
xfce_start || fail "the Xfce session did not start"
owns=1
wait_for pulse_up || fail "PulseAudio does not answer"
if [ "$check" = meeting ]; then
    rm -rf "$held"
    mkdir -m 0700 "$held"
    probe_load
fi
status=0
python3 -B -c "$runner" "$check" "$captures" "$held" "$hold" > zoom.out 2>&1 || status=$?
cat zoom.out
failed=$(sed -n 's/^zoom: failed: //p' zoom.out | head -n 1)
[ -z "$failed" ] || fail "$failed"
[ "$status" = 0 ] || fail "the probe exited $status: $(tail -n 1 zoom.out)"
grep -qx "zoom: result: $check: pass" zoom.out || fail "the probe printed no result"
echo "zoom: result: $check: pass"
