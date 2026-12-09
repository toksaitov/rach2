#!/bin/sh
# mic.sh: the Lenovo's internal microphone through PulseAudio, as the native
# case mic/internal of gpu.cases checks it on the release's trial boot.
#
#   mic.sh LINUX
#
# Run as root by etude-guest in the case's workspace, which holds xfce.sh,
# deskprobe.py and frame.py. LINUX, tests/graphics/ref/lenovo-desktops/linux,
# has Linux's levels on this machine, which the script prints beside its
# own. The script starts the Xfce session, whose services PulseAudio is one
# of, and requires:
#
#   loopback  the boot has no rach2.audio.loopback, so capture reads the
#             codec, not the kernel's own playback
#   source    PulseAudio's default source is oss_input
#   pin       /proc/audio's input path records the internal microphone's
#             pin; the line is printed with the ADC
#   muted     with the source muted, 11 s of signed 16-bit stereo at 48 kHz
#             through parec, of which the last 10 s are measured
#   unmuted   the same with the source unmuted, in the same session, at 100%
#             source volume, as Linux's pair was taken
#   stream    after each recording /proc/audio's capture stream runs, with
#             no overrun, so no frame lost, and its count of frames handed
#             over has advanced by the frames recorded at least
#   level     the unmuted level at least 6 dB above the muted; each is the
#             RMS of both channels in dBFS with a floor of one least
#             significant bit, so digital silence reads -90.309
#
# A recording is measured by its bytes: parec's output ends at 11 s of
# frames, and no clock is read. The unmuted recording is of the room, so the
# desktop user alone writes and reads it, mode 0600 in `out`, mode 0700, and
# it is deleted as soon as it is measured, and on every exit. The script
# leaves the source's mute as it found it and the session as it found it,
# and fails when the session is not. The last line is `mic: result: pass`
# or `fail: why`, and the status 0 on a pass.
set -eu

[ $# -eq 1 ] || {
    echo "usage: mic.sh LINUX" >&2
    exit 2
}
linux=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
tag=mic
rate=48000
found_mute=''

fail()
{
    echo "mic: result: fail: $*"
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    status=$?
    rm -f "$out"/*.raw
    if [ -n "$found_mute" ] && [ -n "$session_pid" ]; then
        as_session pactl set-source-mute oss_input "$found_mute" 2> /dev/null || :
    fi
    session_restore && return 0
    if [ "$status" = 0 ]; then
        echo "mic: result: fail: the session was not left as it was found"
        exit 1
    fi
    echo "mic: cleanup: the session was not left as it was found" >&2
}

# shellcheck source=tests/native/xfce.sh
. ./xfce.sh
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# capture_field KEY: the value after KEY on /proc/audio's capture line.
capture_field()
{
    awk -v k="$1" '$1 == "capture" { for (i = 2; i < NF; i++) if ($i == k) print $(i + 1) }' /proc/audio
}

pulse_up() { [ -S "/run/user/$uid/pulse/native" ] && as_session pactl info > /dev/null 2>&1; }

# record NAME MUTE: set the source's mute, record 11 s into $out/NAME.raw,
# check the kernel's capture stream and print the last 10 s' level, which
# $level then holds.
record()
{
    as_session pactl set-source-mute oss_input "$2" || fail "$1: the source's mute would not change"
    running=$(capture_field running) before=$(capture_field frames)
    [ "$running" = 1 ] && [ -n "$before" ] || before=0
    # shellcheck disable=SC2016 # the inner shell expands them
    as_session sh -c 'parec --raw --format=s16le --rate="$1" --channels=2 --device=oss_input |
        head -c "$2" > "$3"' sh "$rate" "$((rate * 4 * 11))" "$out/$1.raw" ||
        fail "$1: parec exited $?"
    running=$(capture_field running) after=$(capture_field frames)
    overruns=$(capture_field overruns) device=$(capture_field rate)
    [ -n "$after" ] && [ -n "$device" ] || fail "$1: /proc/audio has no capture line"
    [ "$after" -ge "$before" ] || before=0
    got=$(as_session wc -c "$out/$1.raw" | awk '{ print $1 }')
    [ "$got" = "$((rate * 4 * 11))" ] || fail "$1: the recording has $got bytes"
    # shellcheck disable=SC2016 # the inner shell expands them
    as_session sh -c 'tail -c "$1" "$2" > "$3"' sh "$((rate * 4 * 10))" "$out/$1.raw" "$out/$1.10s.raw" ||
        fail "$1: the last 10 s were not cut"
    line=$(as_session python3 "$probe" rms "$out/$1.10s.raw") || fail "$1: the recording was not measured"
    rm -f "$out/$1.raw" "$out/$1.10s.raw"
    level=$(echo "$line" | awk '{ print $5 }')
    echo "mic: $1: $line"
    echo "mic: $1: capture running $running, rate $device, frames $before to $after, overruns $overruns"
    [ "$running" = 1 ] || fail "$1: the kernel's capture stream does not run"
    [ "$overruns" = 0 ] || fail "$1: the capture stream has $overruns overruns"
    # The device's frames for the 11 s recorded, at the device's own rate.
    need=$((11 * device))
    [ "$((after - before))" -ge "$need" ] ||
        fail "$1: the capture stream advanced $((after - before)) frames, fewer than the $need recorded"
}

desk_init
if grep -qw 'rach2\.audio\.loopback' /proc/cmdline; then
    fail "the boot has rach2.audio.loopback, so capture reads the kernel's playback"
fi
[ -r /proc/audio ] || fail "no /proc/audio"
xfce_start || fail "the Xfce session did not start"
wait_for pulse_up || fail "PulseAudio does not answer on /run/user/$uid/pulse/native"
source=$(as_session pactl info | sed -n 's/^Default Source: //p')
echo "mic: source: default ${source:-none}"
[ "$source" = oss_input ] || fail "PulseAudio's default source is ${source:-none}, not oss_input"
input=$(grep '^input adc ' /proc/audio) || fail "/proc/audio has no input path"
echo "mic: pin: $input"
pin=$(echo "$input" | awk '{ for (i = 1; i < NF; i++) if ($i == "pin") print $(i + 1) }')
internal=$(echo "$input" | awk '{ for (i = 1; i < NF; i++) if ($i == "int-mic") print $(i + 1) }')
[ -n "$pin" ] && [ "$pin" != 0 ] && [ "$pin" = "$internal" ] ||
    fail "the input path records pin ${pin:-none}, and the internal microphone's is ${internal:-none}"
if command -v mixer > /dev/null; then mixer 2>&1 | sed 's/^/mic: mixer: /'; fi
found_mute=$(as_session pactl get-source-mute oss_input | awk '{ print ($2 == "yes") ? 1 : 0 }')
as_session pactl set-source-volume oss_input 100% || fail "the source's volume would not be set"

record muted 1
muted=$level
record unmuted 0
unmuted=$level
echo "mic: level: muted $muted dBFS, unmuted $unmuted dBFS; Linux's $(linux_figure mic-muted) and $(linux_figure mic-unmuted)"
awk -v a="$unmuted" -v b="$muted" 'BEGIN { exit !(a - b >= 6) }' ||
    fail "the unmuted level, $unmuted dBFS, is not 6 dB above the muted, $muted dBFS"
echo "mic: result: pass"
