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
# The meeting is silent, as Linux's was: the script loads into the session's
# PulseAudio a null sink, `probe`, and its monitor remapped as the source
# `probe_mic`, makes them the defaults, so that Zoom's ringtone, its replay
# and the probe's voice go into the sink and reach Zoom as its microphone,
# and puts back the defaults and unloads both on every exit. The camera is
# live in both checks and sees the room, so the captures that can hold its
# picture are deleted on every exit, every capture of the meeting's and the
# preview's of start's; a step that runs either case is announced ten
# minutes before, as the machine skill says. The script saves the desktop
# user's ~/.config/zoomus.conf before Zoom starts and puts it back on every
# exit, ends every process of /opt/zoom, removes what Zoom made in a home
# that had none of it, ~/.zoom and ~/.cache/zoom, and leaves the session as
# it found it. The probe prints `zoom: result: ROW: ...` for each row that
# held and `zoom: failed: ROW: ...` for each that did not; the last line is
# `zoom: result: CHECK: pass` or `fail: why`, and the status 0 on a pass.
set -eu

check=${1:-}
tag=zoom
conf_state='' made='' modules='' found_sink='' found_source=''

fail()
{
    echo "zoom: result: $check: fail: $*"
    exit 1
}

# zoom_pids: the pids of the processes whose program is under /opt/zoom.
zoom_pids()
{
    for exe in /proc/[0-9]*/exe; do
        case $(readlink "$exe" 2> /dev/null) in
            /opt/zoom/*) pid=${exe#/proc/}; echo "${pid%/exe}" ;;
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
    # shellcheck disable=SC2046 # process ids
    end_pids $(zoom_pids) || echo "zoom: cleanup: a process of /opt/zoom is left" >&2
    probe_unload
    session_restore || echo "zoom: session: not left as it was found" >&2
    case $check in
        meeting) rm -f "$out"/*.png ;;
        start) rm -f "$out"/preview-*.png ;;
    esac
    case $conf_state in
        kept) cp -p "$here/zoomus.found" "$conf" ;;
        absent) rm -f "$conf" ;;
    esac
    for path in $made; do
        rm -rf "$path"
    done
}

# shellcheck source=tests/native/xfce.sh
. ./xfce.sh
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# keep_found: record the desktop user's settings file, so that cleanup puts
# it back, and what of Zoom's the home lacks, so that cleanup removes it.
keep_found()
{
    home=$(getent passwd "$desk" | cut -d : -f 6)
    [ -d "$home" ] || fail "no home of $desk"
    conf=$home/.config/zoomus.conf
    for path in "$home/.zoom" "$home/.cache/zoom"; do
        [ -e "$path" ] || made="$made $path"
    done
    if [ -e "$conf" ]; then
        cp -p "$conf" "$here/zoomus.found"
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
# monitor, and its evidence in the desktop user's directory of the
# workspace.
runner='
import importlib.util
from pathlib import Path
import sys


def load(name):
    spec = importlib.util.spec_from_file_location(name, name + ".py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


check, out = sys.argv[1:3]
zoom, camera = load("zoom"), load("camera")
try:
    zoom.CAMERA = camera.find_camera("lenovo")[0]
except (OSError, ValueError) as error:
    sys.exit("zoom: camera: %s" % error)
zoom.say("zoom: camera: %s" % zoom.CAMERA)
zoom.OUT = Path(out)
zoom.MONITOR = "probe.monitor"
zoom.GUEST = "Rach2 Lenovo"
failures = (zoom.Start(300) if check == "start" else zoom.Meeting()).run()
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
keep_found
xfce_start || fail "the Xfce session did not start"
wait_for pulse_up || fail "PulseAudio does not answer"
[ "$check" = start ] || probe_load
status=0
python3 -B -c "$runner" "$check" "$out" > zoom.out 2>&1 || status=$?
cat zoom.out
failed=$(sed -n 's/^zoom: failed: //p' zoom.out | head -n 1)
[ -z "$failed" ] || fail "$failed"
[ "$status" = 0 ] || fail "the probe exited $status: $(tail -n 1 zoom.out)"
grep -qx "zoom: result: $check: pass" zoom.out || fail "the probe printed no result"
echo "zoom: result: $check: pass"
