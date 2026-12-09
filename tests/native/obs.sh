#!/bin/sh
# shellcheck disable=SC2154 # xfce.sh sets here, desk, out, session_pid, started
# obs.sh: OBS Studio records the Lenovo's whole screen with sound, encoding
# H.264 on the GPU through VA-API, as the native case obs of gpu.cases checks
# it on the release's trial boot, against OBS under Linux on the same machine
# (dev-log/91-obs/91-2.md).
#
#   obs.sh vaapi [VCS0]
#   obs.sh x264 PRESET KBPS OUTPUT
#
# Run as root by etude-guest in the case's workspace, which holds xfce.sh,
# deskprobe.py and frame.py, the Xfce session's helpers; obsws.py, which
# drives OBS through its WebSocket server; obsdecode.c, the decoder; and
# pattern.c, pattern.h, consumer.c and cc.sh of tests/graphics/screencast,
# the moving pattern's client. The script compiles the client and the
# decoder with the root's GCC, the decoder against the root's FFmpeg 7.1
# libraries, which OBS uses. The case's `private` directory holds OBS's
# configuration, the recording and the tone.
#
# In Xfce on i915 at the panel's 1366x768, OBS 30.2.3 starts with the profile
# OBS ran with under Linux (91-2a): the Advanced output mode, a Matroska
# recording of a 1366x768 canvas at 60 frames a second in NV12, BT.709 in
# limited range, the screen through the portal's ScreenCast as its one
# source, and Desktop Audio on a null sink of PulseAudio's own, rach2_obs,
# which plays nothing aloud. With `vaapi` it encodes with ffmpeg_vaapi_tex,
# CBR at 6000 kb/s with a 2 s keyframe interval, on the render node; with
# `x264`, the profile 91-5e qualifies if the GPU cannot encode, with obs_x264
# at PRESET and KBPS. The pattern client draws full screen above OBS, OBS
# records 30 s, and 3 s in a 1 kHz tone of 8 s at -12 dBFS plays into the
# sink. The rows:
#
#   encoder   vaapi: the log has the VAAPI encoder's settings, no fallback
#             to the encoder that copies frames to the processor, no x264,
#             and its profiler has gpu_encode_frame, the texture path's;
#             x264: the log has the x264 encoder's settings and no VAAPI
#   frames    the recording output's frames at least 90% of Linux's, 1819
#             for vaapi and OUTPUT for x264, and those skipped for encoding
#             lag at most 1% of the frames drawn
#   file      one H.264 track at 1364x768, as OBS writes a 1366-pixel
#             canvas, of at least 90% of the 1818 frames Linux's file held,
#             or of OUTPUT; and an AAC track
#   pattern   the pattern in at least 99% of the frames; new pictures of it
#             at least 80% of what the portal gave Linux's consumer at this
#             mode, 56.55 a second (88-9a), the bound desktops/screencast
#             sets, over the file's frames at 60 a second; the steps the
#             screen advanced at least 90% of the new pictures; and at most
#             1% of them a step back (obsdecode.c says how each is read)
#   tone      the audio's strongest frequency within 10 Hz of 1 kHz and its
#             level within 6 dB of -12 dBFS for at least 7 s
#   vcs0      vaapi: the requests the i915 driver retired on the video ring,
#             vcs0, rose during the recording by at least VCS0, the threshold
#             91-5c set between OBS's VAAPI and x264 recordings on Rach2; an
#             x264 run prints the rise and does not judge it, and a vaapi run
#             without VCS0 prints it and fails
#
# The script writes no file of the desktop user's: OBS runs with its
# configuration home in `private`, and the portal's chooser is turned off by
# a portal-wlr of the script's own, started in place of the session's with
# its own settings, `chooser_type=none`, since no person is there to choose
# the output. OBS's WebSocket server, which listens on every address,
# requires a password made for the run, kept in `private/config`, a
# directory of the desktop user's mode 0700. The recording is the one file
# of `private/rec` that OBS's reply names, and the script reads OBS's log
# and reads and removes the recording as the desktop user, since that user
# controls the paths. Every exit ends what it started, unloads the null
# sink, and leaves the session as it found it, with the volume at `mixer vol
# 1`. OBS's log and the figures are printed, since a passed case's workspace
# is removed. Each row prints `obs: ROW: ...`; the last line is `obs:
# result: MODE: pass` or `fail: why`, and the status 0 on a pass.
set -eu
mode=${1:-}
# shellcheck disable=SC2034 # xfce.sh reads it
tag=obs
canvas_w=1366 canvas_h=768
seconds=30
# Linux's figures on the Lenovo (91-2a's VAAPI recording, 88-9a's
# ScreenCast rate at the panel's mode).
linux_output=1819 linux_file=1818 linux_rate=56.55
vcs0_min='' preset='' kbps=''
case $mode in
    vaapi) [ $# -le 2 ] && vcs0_min=${2:-} || mode='' ;;
    x264)
        if [ $# -eq 4 ]; then
            preset=$2 kbps=$3 linux_output=$4 linux_file=$4
        else
            mode=''
        fi
        ;;
    *) mode='' ;;
esac
[ -n "$mode" ] || {
    echo "usage: obs.sh vaapi [VCS0] | x264 PRESET KBPS OUTPUT" >&2
    exit 2
}

fail()
{
    echo "obs: result: $mode: fail: $*"
    exit 1
}

pattern_pid='' obs_pid='' tone_pid='' portal_pid='' sink_module=''

# exited PID: whether the process has ended, a zombie not yet reaped among
# them, which kill -0 still finds.
exited()
{
    state=$(sed 's/^.*) \([A-Z]\).*/\1/' "/proc/$1/stat" 2> /dev/null) || return 0
    [ -z "$state" ] || [ "$state" = Z ]
}

# stop PID...: end each of this script's children with TERM, then KILL after
# 10 s, and reap it.
stop()
{
    for pid in "$@"; do
        kill -TERM "$pid" 2> /dev/null || :
        wait_n 100 exited "$pid" || kill -KILL "$pid" 2> /dev/null || :
        wait "$pid" 2> /dev/null || :
    done
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    # shellcheck disable=SC2086 # process ids
    stop $pattern_pid $tone_pid $obs_pid $portal_pid
    if [ -n "$sink_module" ] && [ -n "$session_pid" ]; then
        as_session pactl unload-module "$sink_module" 2> /dev/null || :
    fi
    session_restore || echo "obs: session: not left as it was found" >&2
    if command -v mixer > /dev/null; then mixer vol 1 > /dev/null || :; fi
}

# shellcheck source=tests/native/xfce.sh
. ./xfce.sh
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

priv=$here/private
ws_pass=$priv/config/obsws.pass
[ -d "$priv" ] || fail "no private directory: the case needs the private fixture"
for f in obsws.py obsdecode.c pattern.c pattern.h consumer.c cc.sh; do
    [ -r "$f" ] || fail "no $f in the workspace"
done

# build: the pattern's client, as desktops.sh builds it, and the decoder,
# with GCC, since /bin/cc on a native case's path may be TinyCC.
build()
{
    lib=/usr/lib/x86_64-linux-gnu
    rm -rf bin
    if ! PATH=/usr/bin:$PATH sh cc.sh "$here" "$here/bin" > build.out 2>&1 ||
        ! /usr/bin/gcc -O2 -Wall -I"$here" -o bin/obsdecode obsdecode.c \
            $lib/libavformat.so.61 $lib/libavcodec.so.61 $lib/libavutil.so.59 -lm >> build.out 2>&1; then
        cat build.out
        fail "the pattern's client or the decoder did not compile"
    fi
    chmod -R a+rX bin obsws.py
}

# panel_mode: the first mode of the connected output, its preferred one.
panel_mode()
{
    for status in /sys/class/drm/card*-*/status; do
        [ "$(cat "$status" 2> /dev/null)" = connected ] || continue
        head -n 1 "${status%status}modes"
        return
    done
}

# vcs0: the requests the i915 driver has retired on the video ring, the
# first number after "retired" in vcs0's part of i915_engine_info.
vcs0()
{
    for info in /sys/kernel/debug/dri/*/i915_engine_info; do
        [ -r "$info" ] || continue
        awk '/^[^ \t]/ { in_vcs = $1 == "vcs0"; next }
            in_vcs && tolower($0) ~ /retired/ {
                line = tolower($0); sub(/.*retired[^0-9]*/, "", line)
                if (line ~ /^[0-9]/) { sub(/[^0-9].*/, "", line); print line; exit }
            }' "$info"
        return
    done
}

# profile: OBS's settings in private/config, as obs.sh's header gives them.
profile()
{
    c=$priv/config/obs-studio
    rm -rf "$priv/config" "$priv/cache" "$priv/rec"
    mkdir -p "$c/basic/profiles/Rach2" "$c/basic/scenes" "$c/plugin_config/obs-websocket" \
        "$priv/cache" "$priv/rec"
    # LastVersion is 30.2.3 as libobs packs it, so no first-run wizard runs.
    printf '[General]\nFirstRun=true\nLastVersion=%d\nConfirmOnExit=false\n[BasicWindow]\nWarnBeforeStoppingRecord=false\nWarnBeforeStartingStream=false\n' \
        $(((30 << 24) | (2 << 16) | 3)) > "$c/global.ini"
    if [ "$mode" = vaapi ]; then
        encoder=ffmpeg_vaapi_tex
        printf '{"vaapi_device":"%s","profile":100,"rate_control":"CBR","bitrate":6000,"keyint_sec":2}\n' \
            "$node" > "$c/basic/profiles/Rach2/recordEncoder.json"
    else
        encoder=obs_x264
        printf '{"rate_control":"CBR","bitrate":%s,"preset":"%s","keyint_sec":2}\n' \
            "$kbps" "$preset" > "$c/basic/profiles/Rach2/recordEncoder.json"
    fi
    printf '[General]\nName=Rach2\n[Video]\nBaseCX=%s\nBaseCY=%s\nOutputCX=%s\nOutputCY=%s\nFPSType=0\nFPSCommon=60\nColorFormat=NV12\nColorSpace=709\nColorRange=Partial\n[Output]\nMode=Advanced\n[AdvOut]\nRecType=Standard\nRecFilePath=%s\nRecFormat2=mkv\nRecEncoder=%s\nRecTracks=1\n[Audio]\nSampleRate=48000\nChannelSetup=Stereo\n' \
        $canvas_w $canvas_h $canvas_w $canvas_h "$priv/rec" $encoder > "$c/basic/profiles/Rach2/basic.ini"
    # The scene collection: the screen as the one source of the scene, and
    # Desktop Audio, which OBS keeps under the key DesktopAudioDevice1, on
    # the null sink's monitor.
    printf '{"name":"Rach2","current_scene":"Scene","current_program_scene":"Scene","scene_order":[{"name":"Scene"}],"DesktopAudioDevice1":{"id":"pulse_output_capture","versioned_id":"pulse_output_capture","name":"Desktop Audio","settings":{"device_id":"rach2_obs.monitor"},"mixers":255,"volume":1.0,"enabled":true,"muted":false},"sources":[{"id":"scene","versioned_id":"scene","name":"Scene","settings":{"id_counter":1,"items":[{"name":"Screen","id":1,"visible":true,"pos":{"x":0,"y":0},"scale":{"x":1,"y":1},"bounds_type":0,"align":5}]}},{"id":"pipewire-screen-capture-source","versioned_id":"pipewire-screen-capture-source","name":"Screen","settings":{"ShowCursor":false}}]}\n' \
        > "$c/basic/scenes/Rach2.json"
    pass=$(od -An -N24 -tx1 /dev/urandom | tr -d ' \n')
    [ ${#pass} = 48 ] || fail "no password was made for OBS's WebSocket server"
    (
        umask 077
        printf '{"alerts_enabled":false,"auth_required":true,"first_load":false,"server_enabled":true,"server_password":"%s","server_port":4455}\n' \
            "$pass" > "$c/plugin_config/obs-websocket/config.json"
        printf '%s\n' "$pass" > "$ws_pass"
    )
    printf '[screencast]\nchooser_type=none\n' > "$priv/xdpw.conf"
    chown -R "$desk:$desk" "$priv"
    chmod a+rx "$priv"
    chmod 0700 "$priv/config"
}

# ws VERB...: obsws.py's VERB, as a program of the session, with the run's
# password.
ws() { as_session python3 "$here/obsws.py" "$ws_pass" "$@"; }

# portal_owner: the pid that owns portal-wlr's name on the session bus.
portal_owner()
{
    as_session dbus-send --session --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.GetConnectionUnixProcessID \
        string:org.freedesktop.impl.portal.desktop.wlr 2> /dev/null | awk '$1 == "uint32" { print $2 }'
}
own_portal() { [ "$(portal_owner)" = "$portal_pid" ]; }
drawing() { grep -q '^pattern: drawing ' "$out/pattern.log"; }

desk_init
node=''
for n in /dev/dri/renderD*; do
    [ -c "$n" ] && node=$n && break
done
[ -n "$node" ] || fail "no render node"
command -v obs > /dev/null || fail "no obs: the root was built without GNU_APPS=obs"
build
mode_found=$(panel_mode)
[ "$mode_found" = "${canvas_w}x$canvas_h" ] || fail "the panel's mode is ${mode_found:-none}, not ${canvas_w}x$canvas_h"
profile
bin/obsdecode tone "$priv/tone.wav" 8 1000 -12 || fail "the tone was not written"
chmod a+r "$priv/tone.wav"

xfce_start || fail "the Xfce session did not start"
wait_for panel_up || fail "xfce4-panel is not on the session bus"
in_session "$out/xdpw.log" /usr/libexec/xdg-desktop-portal-wlr -l DEBUG -r -c "$priv/xdpw.conf"
portal_pid=$started
wait_for own_portal || fail "portal-wlr with the chooser off did not take the portal's name: $(tail -n 3 "$out/xdpw.log")"
sink_module=$(as_session pactl load-module module-null-sink sink_name=rach2_obs \
    sink_properties=device.description=rach2-obs) || fail "the null sink did not load"
as_session pactl set-sink-volume rach2_obs 100% || fail "the null sink's volume was not set"
echo "obs: session: portal-wlr $portal_pid, null sink rach2_obs, module $sink_module, $node"

in_session "$out/obs.out" env XDG_CONFIG_HOME="$priv/config" XDG_CACHE_HOME="$priv/cache" \
    obs --disable-shutdown-check --profile Rach2 --collection Rach2
obs_pid=$started
ws wait 60 || fail "OBS's WebSocket server did not answer: $(tail -n 3 "$out/obs.out")"
ws source $canvas_w $canvas_h 60 || fail "the screen source has not the panel's size"
audio=$(ws input 'Desktop Audio') || fail "OBS has no Desktop Audio"
[ "$audio" = 'kind=pulse_output_capture device_id=rach2_obs.monitor' ] ||
    fail "Desktop Audio is $audio, not the null sink's monitor"
echo "obs: start: OBS $obs_pid, Desktop Audio $audio"

in_session "$out/pattern.log" "$here/bin/pattern" -f
pattern_pid=$started
wait_for drawing || fail "the pattern's client drew nothing: $(tail -n 1 "$out/pattern.log")"
grep '^pattern: drawing ' "$out/pattern.log" | tail -n 1
# The compositor shows the client full screen once it has drawn.
sleep 2

before=$(vcs0)
ws start || fail "the recording did not start"
sleep 3
in_session "$out/tone.log" paplay --device=rach2_obs "$priv/tone.wav"
tone_pid=$started
sleep $((seconds - 3))
ws stats > stats.txt || fail "OBS gave no statistics"
ws stop 60 > stop.txt || fail "the recording did not stop"
after=$(vcs0)
sed 's/^/obs: stats: /' stats.txt
file=$(sed -n 's/^path=//p' stop.txt)
stop "$pattern_pid"
pattern_pid=''
grep '^pattern: result:' "$out/pattern.log" || :
# The tone ended 8 s after it began.
tone_status=0
wait "$tone_pid" || tone_status=$?
tone_pid=''
[ "$tone_status" = 0 ] || fail "tone: paplay exited $tone_status: $(tail -n 1 "$out/tone.log")"

# OBS writes its profiler's figures as it exits.
kill -INT "$obs_pid"
wait_for exited "$obs_pid" || fail "OBS did not exit on SIGINT"
wait "$obs_pid" || :
obs_pid=''
found=''
for l in "$priv/config/obs-studio/logs"/*.txt; do
    [ -f "$l" ] && found=$l
done
[ -n "$found" ] || fail "OBS wrote no log"
log=$here/obs.log
as_desk cat "$found" > "$log" || fail "OBS's log $found could not be read"
grep -iE 'vaapi|x264|encoder|texture|fallback|pipewire|pulse|output |skipped|lagged|drawn frames|frames output|gpu_encode|error|fail' "$log" |
    sed 's/^/obs: log: /' | head -n 200

# encoder
case $mode in
    vaapi)
        grep -q '\[FFmpeg VAAPI encoder: ' "$log" || fail "encoder: the VAAPI encoder did not start"
        ! grep -q 'VAAPI: Falling back to' "$log" || fail "encoder: VAAPI fell back to $(sed -n 's/.*Falling back to \([^ ]*\).*/\1/p' "$log" | head -n 1)"
        ! grep -q '\[x264 encoder: ' "$log" || fail "encoder: x264 encoded"
        grep -q 'gpu_encode_frame' "$log" || fail "encoder: the profiler has no gpu_encode_frame"
        echo "obs: encoder: ffmpeg_vaapi_tex, gpu_encode_frame in the profiler"
        ;;
    x264)
        grep -q '\[x264 encoder: ' "$log" || fail "encoder: the x264 encoder did not start"
        ! grep -q '\[FFmpeg VAAPI encoder: ' "$log" || fail "encoder: VAAPI encoded"
        echo "obs: encoder: obs_x264 at $preset, $kbps kb/s"
        ;;
esac

# frames
output=$(sed -n "s/.*Output '[^']*': Total frames output: \([0-9]*\).*/\1/p" "$log" | head -n 1)
[ -n "$output" ] || fail "frames: the log has no frames output"
skip=$(sed -n 's/.*skipped frames due to encoding lag: \([0-9]*\)\/\([0-9]*\).*/\1 \2/p' "$log" | head -n 1)
# OBS logs the skipped frames only when there were some.
# shellcheck disable=SC2086 # two numbers
set -- ${skip:-0 $output}
echo "obs: frames: $output output, $1 of $2 skipped for encoding lag; Linux's $linux_output"
[ $((output * 10)) -ge $((linux_output * 9)) ] || fail "frames: $output output, under 90% of Linux's $linux_output"
[ $(($1 * 100)) -le "$2" ] || fail "frames: $1 of $2 skipped for encoding lag, over 1%"

# file, pattern, tone
name=${file#"$priv/rec/"}
case $name in
    "$file" | '' | */* | . | ..) fail "file: OBS named ${file:-no file}, not a file of $priv/rec" ;;
esac
size=$(as_desk stat -c %s -- "$file") && [ "$size" -gt 0 ] ||
    fail "file: OBS's recording $file is empty or cannot be read"
echo "obs: file: $file, $size bytes"
as_desk bin/obsdecode measure "$file" $canvas_w 1000 -12 > decode.txt || fail "file: the recording did not decode"
cat decode.txt
as_desk rm -f -- "$file"
video=$(sed -n 's/^obsdecode: video: \([^ ]*\) \([0-9x]*\), \([0-9]*\) frames$/\1 \2 \3/p' decode.txt)
# shellcheck disable=SC2086 # the decoder's words
set -- $video
[ "${1:-}" = h264 ] && [ "${2:-}" = 1364x$canvas_h ] || fail "file: the video is ${1:-none} ${2:-}, not h264 1364x$canvas_h"
frames=$3
[ $((frames * 10)) -ge $((linux_file * 9)) ] || fail "file: $frames frames, under 90% of Linux's $linux_file"
grep -q '^obsdecode: audio: aac ' decode.txt || fail "file: no AAC audio"
steps=$(sed -n 's/^obsdecode: steps: read \([0-9]*\), distinct \([0-9]*\), backward \([0-9]*\), advance \(-*[0-9]*\), .*/\1 \2 \3 \4/p' decode.txt)
# shellcheck disable=SC2086 # the decoder's words
set -- $steps
[ $# -eq 4 ] || fail "pattern: the decoder printed no steps"
read=$1 distinct=$2 backward=$3 advance=$4
need=$(awk -v r="$linux_rate" -v f="$frames" 'BEGIN { n = 0.8 * r * f / 60; print (n == int(n)) ? n : int(n) + 1 }')
echo "obs: pattern: $read of $frames frames, $distinct new pictures (at least $need), advance $advance, $backward back"
[ $((read * 100)) -ge $((frames * 99)) ] || fail "pattern: in $read of $frames frames, under 99%"
[ "$distinct" -ge "$need" ] || fail "pattern: $distinct new pictures, under 80% of Linux's rate's $need"
[ $((advance * 10)) -ge $((distinct * 9)) ] || fail "pattern: advanced $advance steps over $distinct new pictures"
[ $((backward * 100)) -le "$distinct" ] || fail "pattern: $backward of $distinct new pictures went back"
tone=$(sed -n 's/^obsdecode: tone: \([0-9.]*\) s .*/\1/p' decode.txt)
awk -v t="${tone:-0}" 'BEGIN { exit !(t >= 7) }' || fail "tone: ${tone:-0} s of the tone, under 7 s"
echo "obs: tone: $tone s"

# vcs0
if [ -n "$before" ] && [ -n "$after" ]; then
    rise=$((after - before))
    echo "obs: vcs0: retired $before before, $after after, rise $rise${vcs0_min:+, at least $vcs0_min}"
else
    rise=''
    echo "obs: vcs0: no count of retired requests in i915_engine_info"
fi
if [ "$mode" = vaapi ]; then
    [ -n "$rise" ] || fail "vcs0: i915_engine_info gives vcs0 no retired count"
    [ -n "$vcs0_min" ] || fail "vcs0: no threshold given; the rise was $rise"
    [ "$rise" -ge "$vcs0_min" ] || fail "vcs0: rose by $rise, under $vcs0_min"
fi
echo "obs: result: $mode: pass"
