#!/bin/sh
# zoom.sh: Zoom in the Xfce session on the Lenovo, as the native cases
# zoom/* of gpu.cases check it on the release's trial boot: Debian's Zoom,
# unchanged, started from the menu by keys written to the keyboard's event
# device, and its test meeting with the machine's own camera, microphone and
# screen.
#
#   zoom.sh start LINUX
#   zoom.sh meeting LINUX
#
# Run as root by etude-guest in the case's workspace, which holds xfce.sh,
# deskprobe.py and frame.py, on a root built with the apps layer
# (GNU_APPS=all). LINUX, tests/graphics/ref/lenovo-desktops/linux, has what
# Zoom's runs under Linux gave: the keys that work its windows, which are
# the same on both systems, and the meeting's figures on this machine.
#
#   start    window    the Whisker menu starts `Zoom Workplace` from its
#                      desktop entry, and a window of that title appears
#            sound     PulseAudio lists a client whose
#                      application.process.binary is zoom
#            buses     the session bus and the system bus each name a
#                      connection whose process is a program of /opt/zoom
#            settings  5 minutes after the window appeared Zoom still runs,
#                      and the keys LINUX gives open a window titled
#                      Settings, which the capture shows
#            preview   when LINUX gives the keys of the settings' video
#                      page: Zoom has the camera's node open, and two
#                      captures a second apart differ
#            conf      uid 1001 changes a setting in ~/.config/zoomus.conf;
#                      after a second session and a second run of Zoom the
#                      file still has the changed value
#            kernel    the kernel logged no fault of a process of /opt/zoom
#   meeting  Zoom joins its public test meeting, https://zoom.us/test, with
#            no account, by the address and keys LINUX gives, turns its
#            video on and shares the whole screen: Zoom has the camera's
#            node open and the screen changes; PulseAudio has a recording
#            stream of Zoom's that is not corked; PipeWire has an active
#            link from portal-wlr to Zoom's node, and the type of the
#            buffers portal-wlr made for it is the one Zoom took under
#            Linux. It reads neither Zoom's input level nor Zoom's own
#            share statistics. The case joins that meeting and no other,
#            signs in to nothing and enters no credential.
#
# The script saves ~/.config/zoomus.conf and portal-wlr's settings of the
# desktop user before its first change and puts them back on every exit,
# ends every process of /opt/zoom, removes what Zoom made in a home that
# had none of it, ~/.zoom and ~/.cache/zoom, and leaves the session as it
# found it. The meeting has the camera and the microphone live and the
# screen shared, so its step is announced ten minutes before, as the
# machine skill says. Each row prints `zoom: ROW: ...`; the last line is
# `zoom: result: CHECK: pass` or `fail: why`, and the status 0 on a pass.
set -eu

check=${1:-}
tag=zoom
# The setting the conf row changes: one Zoom writes with its defaults, and
# whose value changes nothing the rows read.
setting=enableMiniWindow
conf_state='' chooser_state='' chooser_dir_made=0 made='' sampler='' portal=''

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

# zoom_end: end every process of /opt/zoom.
zoom_end()
{
    # shellcheck disable=SC2046 # process ids
    end_pids $(zoom_pids)
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$sampler" ] || kill "$sampler" 2> /dev/null || :
    [ -z "$portal" ] || end_pids "$portal" || :
    zoom_end || echo "zoom: cleanup: a process of /opt/zoom is left" >&2
    session_restore || echo "zoom: session: not left as it was found" >&2
    case $conf_state in
        kept) cp -p "$here/zoomus.found" "$conf" ;;
        absent) rm -f "$conf" ;;
    esac
    case $chooser_state in
        kept) cp -p "$here/chooser.found" "$chooser" ;;
        absent)
            rm -f "$chooser"
            [ "$chooser_dir_made" = 0 ] || rmdir "${chooser%/*}" 2> /dev/null || :
            ;;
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

# keep_found: record the desktop user's files the case changes, so that
# cleanup puts them back, and what of Zoom's the home lacks, so that cleanup
# removes it.
keep_found()
{
    home=$(getent passwd "$desk" | cut -d : -f 6)
    [ -d "$home" ] || fail "no home of $desk"
    conf=$home/.config/zoomus.conf
    chooser=$home/.config/xdg-desktop-portal-wlr/config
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

# chooser_off: turn portal-wlr's chooser off in the desktop user's own
# settings for the meeting's share, keeping the file found for cleanup.
chooser_off()
{
    if [ -e "$chooser" ]; then
        cp -p "$chooser" "$here/chooser.found"
        chooser_state=kept
    else
        [ -d "${chooser%/*}" ] || chooser_dir_made=1
        chooser_state=absent
    fi
    install -d -o "$desk" -g "$desk" "$home/.config" "${chooser%/*}"
    printf '[screencast]\nchooser_type=none\n' > "$chooser"
    chown "$desk:$desk" "$chooser"
}

# keys_of KEY: the words of LINUX's line KEY, which deskprobe.py keys reads,
# or nothing.
keys_of() { awk -v k="$1" '$1 == k { $1 = ""; print; exit }' "$linux"; }

# press_keys KEY: write the keys LINUX gives as KEY; 1 when it gives none.
press_keys()
{
    words=$(keys_of "$1")
    [ -n "$words" ] || return 1
    # shellcheck disable=SC2086 # the words of a key sequence
    press $words
}

window_up() { has_toplevel title 'Zoom Workplace'; }
settings_up() { has_toplevel title Settings; }
pulse_up() { [ -S "/run/user/$uid/pulse/native" ] && as_session pactl info > /dev/null 2>&1; }
sound_client() { as_session pactl list clients 2> /dev/null | grep -q 'application.process.binary = "zoom"'; }

# meeting_up: whether the compositor lists a window of Zoom's, whatever its
# title, which a meeting changes.
meeting_up() { toplevels 2> /dev/null | grep -qi zoom; }

# recording: whether PulseAudio has a recording stream of Zoom's that is
# not corked.
recording()
{
    as_session pactl list source-outputs 2> /dev/null | awk '
        /^Source Output/ { corked = "" }
        /Corked: / { corked = $2 }
        /application.process.binary = "zoom"/ { if (corked == "no") found = 1 }
        END { exit !found }'
}

# linked: whether PipeWire has an active link from a node of portal-wlr's
# to one of Zoom's; links.out keeps the nodes and links read.
linked()
{
    as_session python3 "$probe" links zoom > links.out 2> /dev/null &&
        grep -q '^link [0-9]* xdg-desktop-portal-wlr [0-9]* active$' links.out
}

# zoom_start: start Zoom from the Whisker menu and wait for its window,
# three minutes at most, since its first start unpacks its own caches.
zoom_start()
{
    ! window_up || fail "window: a Zoom window is there before the menu started one"
    open_menu 'Zoom Workplace' || fail "window: the keys were not written"
    wait_n 1800 window_up || fail "window: no window titled Zoom Workplace: $(toplevels 2>&1 | tr '\n' ' ')"
}

# camera_open: whether a process of /opt/zoom has a video4linux node open.
camera_open()
{
    for pid in $(zoom_pids); do
        for fd in "/proc/$pid/fd"/*; do
            case $(readlink "$fd" 2> /dev/null) in
                /dev/video*) return 0 ;;
            esac
        done
    done
    return 1
}

# screen_changes NAME: two captures a second apart, and the pixels that
# differ between them, which $changed then holds.
screen_changes()
{
    capture "$out/$1-a.png" || fail "$1: no capture of the screen"
    sleep 1
    capture "$out/$1-b.png" || fail "$1: no capture of the screen"
    line=$(python3 "$probe" differ "$out/$1-a.png" "$out/$1-b.png") || fail "$1: the captures were not compared"
    changed=$(echo "$line" | awk '{ print $2 }')
    echo "zoom: $1: $line"
}

# faults: the kernel's fault lines since the line $last that name a pid of
# zoom.pids, the pids of /opt/zoom's processes sampled while they ran.
faults()
{
    new_log "$last" | grep 'vm: fault: killing pid ' > faults.log || :
    sort -u zoom.pids | while read -r pid; do
        grep "killing pid $pid:" faults.log || :
    done
}

case $check in
    start | meeting) [ $# -eq 2 ] || check='' ;;
    *) check='' ;;
esac
[ -n "$check" ] || {
    echo "usage: zoom.sh start|meeting LINUX" >&2
    exit 2
}
linux=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
[ -r "$linux" ] || fail "no $2"
desk_init
[ -x /opt/zoom/zoom ] || fail "no /opt/zoom/zoom: the root was built without the apps layer"
echo "zoom: version: $(cat /opt/zoom/version.txt 2> /dev/null)"
keep_found
last=$(dmesg | tail -n 1)
: > zoom.pids
# The pids of Zoom's processes, each 5 s, for the kernel row: a process
# that faulted is gone when the log is read.
(while :; do zoom_pids >> zoom.pids; sleep 5; done) &
sampler=$!

if [ "$check" = meeting ]; then
    url=$(linux_figure zoom-meeting-address)
    linux_type=$(linux_figure zoom-buffer-type)
    [ -n "$url" ] && [ -n "$linux_type" ] ||
        fail "zoom-meeting-address or zoom-buffer-type is not recorded in $2 yet"
    for step in join video share leave; do
        [ -n "$(keys_of "zoom-$step-keys")" ] || fail "zoom-$step-keys is not recorded in $2 yet"
    done
    chooser_off
    xfce_start || fail "the Xfce session did not start"
    wait_for pulse_up || fail "PulseAudio does not answer"
    wait_for panel_up || fail "xfce4-panel is not on the session bus"
    # The session's portal-wlr replaced by one that logs each buffer it
    # makes, as tests/graphics/screencast/run.sh does.
    as_session /usr/libexec/xdg-desktop-portal-wlr -l TRACE -r > "$out/xdpw.log" 2>&1 &
    portal=$!
    as_session zoom "$url" > "$out/zoom.log" 2>&1 &
    wait_n 1800 meeting_up || fail "join: no window of Zoom's: $(toplevels 2>&1 | tr '\n' ' ')"
    press_keys zoom-join-keys || fail "join: the keys were not written"
    press_keys zoom-video-keys || fail "video: the keys were not written"
    wait_for camera_open || fail "video: no process of /opt/zoom has a /dev/video node open"
    screen_changes video
    [ "$changed" -gt 0 ] || fail "video: the screen does not change with the camera on"
    wait_for recording || fail "sound: PulseAudio has no running recording stream of Zoom's"
    echo "zoom: sound: Zoom records from $(as_session pactl info | sed -n 's/^Default Source: //p')"
    press_keys zoom-share-keys || fail "share: the keys were not written"
    wait_for linked || {
        cat links.out
        fail "share: PipeWire has no active link from portal-wlr to a node of Zoom's"
    }
    cat links.out
    types=$(sed -n 's/.*pipewire: selected buffertype \([0-9]*\).*/\1/p' "$out/xdpw.log" | sort -u |
        sed 's/^1$/MemPtr/; s/^2$/MemFd/; s/^3$/DmaBuf/' | tr '\n' ' ')
    types=${types% }
    echo "zoom: share: portal-wlr's buffers ${types:-none}; under Linux $linux_type"
    [ "$types" = "$linux_type" ] || fail "share: Zoom took ${types:-no} buffers, and under Linux $linux_type"
    press_keys zoom-leave-keys || fail "leave: the keys were not written"
    hit=$(faults)
    [ -z "$hit" ] || fail "kernel: $hit"
    echo "zoom: result: meeting: pass"
    exit 0
fi

# window
[ -n "$(keys_of zoom-settings-keys)" ] || fail "zoom-settings-keys is not recorded in $2 yet"
xfce_start || fail "the Xfce session did not start"
wait_for pulse_up || fail "PulseAudio does not answer"
zoom_start
echo "zoom: window: $(toplevels | grep 'Zoom Workplace$')"

# sound
wait_for sound_client || fail "sound: PulseAudio lists no client whose binary is zoom"
echo "zoom: sound: PulseAudio lists Zoom"

# buses
for bus in session system; do
    as_session python3 "$probe" bus "$bus" > "bus-$bus.out" 2>&1 || {
        cat "bus-$bus.out"
        fail "buses: the $bus bus did not answer"
    }
    conn=$(awk '$1 == "conn" && $4 ~ /^\/opt\/zoom\// { print $2, $3, $4; exit }' "bus-$bus.out")
    [ -n "$conn" ] || fail "buses: the $bus bus names no connection of a program of /opt/zoom"
    echo "zoom: buses: $bus: $conn"
done

# settings
left=60
while [ "$left" -gt 0 ]; do
    sleep 5
    left=$((left - 1))
    [ -n "$(zoom_pids)" ] || fail "settings: Zoom ended within 5 minutes of its start"
done
window_up || fail "settings: Zoom's window is gone 5 minutes after its start"
capture "$out/before.png" || fail "settings: no capture of the screen"
press_keys zoom-settings-keys || fail "settings: the keys were not written"
wait_for settings_up || fail "settings: no window titled Settings: $(toplevels 2>&1 | tr '\n' ' ')"
capture "$out/settings.png" || fail "settings: no capture of the screen"
line=$(python3 "$probe" differ "$out/before.png" "$out/settings.png") || fail "settings: the captures were not compared"
echo "zoom: settings: $line"
[ "$(echo "$line" | awk '{ print $2 }')" -gt 0 ] || fail "settings: the capture does not show the settings"

# preview
if [ -n "$(keys_of zoom-preview-keys)" ]; then
    press_keys zoom-preview-keys || fail "preview: the keys were not written"
    wait_for camera_open || fail "preview: no process of /opt/zoom has a /dev/video node open"
    screen_changes preview
    [ "$changed" -gt 0 ] || fail "preview: the camera's preview does not change"
else
    echo "zoom: preview: not checked: $2 gives no zoom-preview-keys, so Zoom under Linux showed none"
fi

# conf
zoom_end || fail "conf: Zoom did not end"
value() { sed -n "s/^$setting=//p" "$conf" | tail -n 1; }
old=$(value)
[ -n "$old" ] || fail "conf: $conf has no $setting: $(grep -c = "$conf" 2> /dev/null) settings"
case $old in
    true) new=false ;;
    false) new=true ;;
    *) fail "conf: $setting is $old, neither true nor false" ;;
esac
as_session sed -i "s/^$setting=.*/$setting=$new/" "$conf" || fail "conf: uid $uid cannot write $conf"
[ "$(value)" = "$new" ] || fail "conf: the change was not written"
owner=$(stat -c %u "$conf")
[ "$owner" = "$uid" ] || fail "conf: $conf belongs to uid $owner"
xfce_start || fail "conf: the second session did not start"
wait_for pulse_up || fail "conf: PulseAudio does not answer"
[ "$(value)" = "$new" ] || fail "conf: the second session's start put $setting back to $(value)"
zoom_start
wait_for sound_client || fail "conf: Zoom's second run did not reach PulseAudio"
zoom_end || fail "conf: Zoom did not end"
[ "$(value)" = "$new" ] || fail "conf: after Zoom's second run $setting is $(value), not $new"
echo "zoom: conf: $setting changed from $old to $new by uid $uid, and kept"

# kernel
hit=$(faults)
[ -z "$hit" ] || fail "kernel: $hit"
echo "zoom: kernel: $(wc -l < faults.log) fault lines, none of $(sort -u zoom.pids | wc -l) pids of /opt/zoom"
echo "zoom: result: start: pass"
