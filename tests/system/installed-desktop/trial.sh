#!/usr/bin/env bash
#
# trial.sh: use the installed system's desktop on a machine of its own and
# judge it by what the machine counts.
#
# Usage: trial.sh PASSWORD [login]
#
# It runs on the machine, as root over SSH, on a system that has check.nix and
# trial.nix beside the desktop, with guest.py beside it, at the login window.
# PASSWORD is the account test's, which reaches the window's keys on standard
# input and is on no command line that systemd logs. It first sets the speaker
# and the panel's light to their lowest. Then it logs in at the window by the
# keyboard, sees the desktop, OpenGL, Vulkan and the video engine drawn by the
# GPU, encodes 10 s of a test pattern through VA-API and decodes it again,
# plays a tone and records through PipeWire, uses the portals, logs out and
# logs in again. Each step prints `trial: STEP: pass` or `trial: STEP: fail:
# WHY`; the pictures and the programs' output are in RACH2_TRIAL_OUT,
# /root/trial by default, and nothing else it makes stays. It sets no limit of
# its own. The status is 0 when every step passed, and 1 at the first failure.
#
# The login operand drives the greeter and stops when the panel is ready.
# RACH2_TRIAL_RENDERER is a pattern for the renderer that OpenGL must name, the
# HD Graphics of the Lenovo by default; with `llvmpipe`, for a rehearsal in
# QEMU, the GPU's counters and the video engine are left out, which it says.
# RACH2_TRIAL_PATH is a directory of the programs it uses that the system lacks,
# which it puts first in the session's PATH too; the caller's PATH must have it.

set -u
password=${1:?usage: trial.sh PASSWORD}
renderer=${RACH2_TRIAL_RENDERER:-HD Graphics}
here=$(cd "$(dirname "$0")" && pwd)
out=${RACH2_TRIAL_OUT:-/root/trial}
last=/var/lib/rach2-greeter/.cache/rach2-greeter/last
mkdir -p "$out"
step=start
# The recording's and the clip's directories, new for each run, which the exit
# removes with the tone and the pictures.
recording='' clip=''
trap 'rm -rf ${recording:+"$recording"} ${clip:+"$clip"} /tmp/trial-tone.wav /tmp/trial-*.png' EXIT

# fail TEXT: say which step failed and why, with a picture, and end.
fail()
{
    echo "trial: $step: fail: $*"
    inside "grim /tmp/trial-fail.png" > /dev/null 2>&1 && cp /tmp/trial-fail.png "$out/"
    exit 1
}

pass()
{
    echo "trial: $step: pass${1:+: $1}"
}

# inside COMMAND: run a line in the desktop session of test.
inside()
{
    systemd-run -q --user --machine=test@ --wait --pipe --collect -- \
        /run/current-system/sw/bin/bash -lc \
        "export WAYLAND_DISPLAY=wayland-0${RACH2_TRIAL_PATH:+ PATH=$RACH2_TRIAL_PATH:\$PATH}; $1" < /dev/null
}

# front: the account of the session in front of the seat.
front()
{
    loginctl show-session "$(loginctl show-seat seat0 -P ActiveSession)" -P Name
}

# requests ENGINE: how many requests the GPU's engine has retired.
requests()
{
    awk -v engine="$1" '$1 == engine { on = 1 }
        on && /Requests submitted:/ { print $NF; exit }' /sys/kernel/debug/dri/*/i915_engine_info
}

# window: wait for the login window in front, and for the scope of its session.
# systemd starts the scope after the account's manager, and a restart of the
# window before that leaves a scope with no process, which counts as failed.
window()
{
    until [ "$(front)" = greeter ] &&
        systemctl is-active -q "session-$(loginctl show-seat seat0 -P ActiveSession).scope"; do
        sleep 1
    done
}

# login: type the name and the password at the window. The window starts at
# the password once it remembers an account, and does not take wtype's Enter
# there, though it does a keyboard's, so it is first made to forget. One that
# has just come up can miss the first keys, so after ten seconds another is
# asked. wtype loses the Enter before a text that it reads from its standard
# input, so a shell reads the password there, which keeps it off the command
# line that systemd logs, and gives it to wtype.
login()
{
    wtype=$(command -v wtype) || fail "no wtype"
    for _ in 1 2 3 4 5; do
        window
        if [ -s "$last" ]; then
            unlink "$last"
            systemctl restart desktop-greeter
            sleep 1
            window
        fi
        sleep 3
        # shellcheck disable=SC2016 # the greeter's shell expands it
        printf '%s\n' "$password" | systemd-run -q --uid=greeter --wait --pipe --collect \
            -E XDG_RUNTIME_DIR="/run/user/$(id -u greeter)" -E WAYLAND_DISPLAY=wayland-0 -- \
            /run/current-system/sw/bin/bash -c 'IFS= read -r p; exec "$0" -d 30 test -k Return "$p" -k Return' "$wtype"
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            sleep 1
            [ "$(front)" != test ] || break 2
        done
        systemctl restart desktop-greeter
    done
    [ "$(front)" = test ] || fail "the window did not log test in"
    until pgrep -u test xfce4-panel > /dev/null && pgrep -u test -f xfce4-power-manager > /dev/null; do
        systemctl is-active -q desktop-session@test || fail "the session ended"
        sleep 1
    done
}

# healthy: no unit of the system or of test has failed.
healthy()
{
    failed=$(systemctl --failed --plain --no-legend
        systemctl --user --machine=test@ --failed --plain --no-legend)
    [ -z "$failed" ] || fail "failed units: $failed"
}

if [ "${2:-}" = login ]; then
    step=login
    login
    pass
    exit 0
fi

step=quiet
for light in /sys/class/backlight/*/brightness; do
    [ ! -e "$light" ] || echo 1 > "$light"
done
# SOUND_MIXER_WRITE_VOLUME, 1 of 100 on both sides.
guest-python -c 'import fcntl, os, struct
fcntl.ioctl(os.open("/dev/mixer", os.O_RDWR), 0xC0044D00, struct.pack("i", 0x0101))' ||
    fail "the volume was not set"
pass

step=system
state=$(systemctl is-system-running --wait)
[ "$state" = running ] || fail "$state: $(systemctl --failed --plain --no-legend)"
pass "$(readlink /run/current-system)"

step=login
login
healthy
inside "grim /tmp/trial-desktop.png" && cp /tmp/trial-desktop.png "$out/"
pass

step=opengl
inside "eglinfo -B -p wayland" > "$out/eglinfo" 2>&1
found=$(sed -n 's/^OpenGL.*renderer.*: //p' "$out/eglinfo" | sort -u | head -n 1)
grep -q "$renderer" <<< "$found" || fail "the renderer is '$found'"
pass "$found"

if [ "$renderer" = llvmpipe ]; then
    echo "trial: gpu, vulkan, video and codec: left out: no GPU of Intel's"
else
    step=gpu
    before=$(requests rcs0)
    inside "timeout 10 es2gears_wayland" > "$out/es2gears" 2>&1
    after=$(requests rcs0)
    [ "$((after - before))" -gt 300 ] || fail "$((after - before)) requests in 10 s of drawing"
    pass "$((after - before)) requests retired in 10 s; $(grep -o '[0-9.]* FPS' "$out/es2gears" | tail -n 1)"

    step=vulkan
    inside "vulkaninfo --summary" > "$out/vulkaninfo" 2>&1
    grep -q "deviceName.*Intel" "$out/vulkaninfo" || fail "no Vulkan device of Intel's"
    pass "$(sed -n 's/.*deviceName *= //p' "$out/vulkaninfo" | head -n 1)"

    step=video
    inside "vainfo --display wayland" > "$out/vainfo" 2>&1
    grep -q "VAProfileH264Main.*VAEntrypointEncSlice" "$out/vainfo" || fail "no H.264 encoder"
    grep -q "VAProfileH264Main.*VAEntrypointVLD" "$out/vainfo" || fail "no H.264 decoder"
    pass

    # FFmpeg goes on in software, without a word, when VA-API fails it, so
    # each pass is judged by the requests the video ring retired: at least one
    # for every two frames, as OBS's recording through VA-API has (obs.sh).
    step=codec
    node=/dev/dri/renderD128
    clip=$(mktemp -d /tmp/trial-codec.XXXXXX) || fail "no directory for the clip"
    before=$(requests vcs0)
    ffmpeg -nostdin -hide_banner -loglevel error -vaapi_device "$node" \
        -f lavfi -i testsrc2=size=1280x720:rate=30 -t 10 -vf format=nv12,hwupload \
        -c:v h264_vaapi -profile:v main -y "$clip/clip.mp4" > "$out/encode" 2>&1 ||
        fail "the encode: $(tail -n 1 "$out/encode")"
    after=$(requests vcs0)
    encoded=$((after - before))
    frames=$(ffprobe -v error -count_packets -select_streams v:0 -show_entries stream=nb_read_packets \
        -of csv=p=0 "$clip/clip.mp4")
    [ "$frames" = 300 ] || fail "the encode gave ${frames:-no} frames, not 300"
    [ "$encoded" -ge 150 ] || fail "$encoded requests on the video ring for 300 frames encoded"
    before=$(requests vcs0)
    ffmpeg -nostdin -hide_banner -loglevel error -hwaccel vaapi -hwaccel_device "$node" \
        -hwaccel_output_format vaapi -i "$clip/clip.mp4" -f null - > "$out/decode" 2>&1 ||
        fail "the decode: $(tail -n 1 "$out/decode")"
    after=$(requests vcs0)
    [ "$((after - before))" -ge 150 ] ||
        fail "$((after - before)) requests on the video ring for 300 frames decoded"
    pass "300 frames of H.264, $encoded requests on the video ring to encode, $((after - before)) to decode"
fi

step=play
guest-python -c 'import math, struct, wave
t = wave.open("/tmp/trial-tone.wav", "wb")
t.setparams((2, 2, 48000, 0, "NONE", None))
t.writeframes(b"".join(struct.pack("<hh", *[int(6000 * math.sin(i * math.pi * 880 / 48000))] * 2)
                       for i in range(48000 * 5)))'
inside "until wpctl inspect @DEFAULT_AUDIO_SINK@ | grep -q rach2-output; do sleep 1; done
    pw-play /tmp/trial-tone.wav" || fail "pw-play: status $?"
cat /proc/audio > "$out/audio-play"
# The driver fills a period of 1120 frames at a time, 214 of them for the tone.
queue=$(grep '^queue' "$out/audio-play")
read -r periods underruns missed <<< "$(awk '/^queue/ {
    for (i = 2; i < NF; i += 2) count[$i] = $(i + 1)
    print count["periods"], count["underruns"], count["missed"] }' "$out/audio-play")"
[ "$periods" -ge 210 ] && [ "$underruns" = 0 ] && [ "$missed" = 0 ] || fail "$queue"
pass "$periods periods, none short and none missed"

step=record
# pw-record ends with status 1 even after a recording that reached its count,
# as check.py says, so a status above 1 fails and the rest is judged by the
# file, which only this run can have written.
if ! recording=$(mktemp -d /tmp/trial-record.XXXXXX) || ! chown test "$recording"; then
    fail "no directory for the recording"
fi
inside "pw-record -n 144000 $recording/record.wav"
status=$?
[ "$status" -le 1 ] || fail "pw-record: status $status"
cat /proc/audio > "$out/audio-record"
guest-python -c 'import struct, sys, wave
t = wave.open(sys.argv[1])
n = t.getnframes()
v = struct.unpack("<%dh" % (n * t.getnchannels()), t.readframes(n))
print("%d frames, from %d to %d" % (n, min(v), max(v)))
sys.exit(n < 144000)' "$recording/record.wav" > "$out/record" 2>&1 || fail "$(cat "$out/record")"
pass "$(cat "$out/record"); $(grep '^capture' "$out/audio-record")"

step=portals
for what in documents dark; do
    inside "guest-python $here/guest.py $what" || fail "$what"
done
pass

step=again
inside "guest-python $here/guest.py keep 'from the first login'" || fail "the keyring took no secret"
inside "xfce4-session-logout --logout"
until [ "$(front)" = greeter ] && ! pgrep -u test xfce4-panel > /dev/null; do sleep 1; done
login
[ "$(inside "guest-python $here/guest.py kept")" = "from the first login" ] ||
    fail "the keyring lost the secret"
healthy
inside "grim /tmp/trial-again.png" && cp /tmp/trial-again.png "$out/"
pass
echo "trial: passed"
