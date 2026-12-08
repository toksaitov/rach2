#!/bin/sh
# linux-guest.sh: the Debian guest's side of linux.sh. It finds the emulated
# camera's capture node under uvcvideo, takes three streams with v4l2-ctl
# and judges each with frames.py: 30 frames of YUYV 640x480, which hold the
# bad frame of counter BAD, then 120 of YUYV 640x480 and 120 of MJPEG
# 1280x720 with no gap.
#
#   sh /tmp/linux-guest.sh BAD
#
# It runs as the guest's user, from /tmp, beside frames.py, with sudo for
# the device, and exits 0 when every stream passes.
set -eu

bad=$1
cd /tmp

say()
{
    echo "uvc: $*"
}

# shellcheck disable=SC2024 # the log is the user's, written by this shell
sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y install v4l-utils > /tmp/apt.log 2>&1 || {
    say "failed: apt-get install v4l-utils"
    tail -n 20 /tmp/apt.log
    exit 1
}

# The capture node is the camera's node whose device capabilities name video
# capture; uvcvideo's other node carries metadata.
dev=
tries=0
while [ -z "$dev" ]; do
    for d in /dev/video*; do
        [ -e "$d" ] || continue
        info=$(sudo v4l2-ctl -d "$d" --info 2>/dev/null) || continue
        case $info in
            *"Rach2 uvcredir camera"*) ;;
            *) continue ;;
        esac
        if echo "$info" | sed -n '/Device Caps/,$p' | grep -q 'Video Capture'; then
            dev=$d
            break
        fi
    done
    [ -z "$dev" ] || break
    tries=$((tries + 1))
    if [ "$tries" -ge 30 ]; then
        say "failed: no capture node of the camera in 30 s"
        sudo dmesg | grep -i -E 'usb|uvc' | tail -n 30
        exit 1
    fi
    sleep 1
done
say "device: $dev"
sudo v4l2-ctl -d "$dev" --info
sudo v4l2-ctl -d "$dev" --list-formats-ext
sudo v4l2-ctl -d "$dev" --list-ctrls
sudo v4l2-ctl -d "$dev" --set-ctrl=brightness=12
sudo v4l2-ctl -d "$dev" --get-ctrl=brightness
sudo dmesg | grep -i -E 'uvc|1209:0001' || true

# capture NAME FORMAT COUNT CHECK...: take COUNT frames of FORMAT into
# NAME.raw, v4l2-ctl's buffer lines into NAME.log, and judge them with
# `frames.py stream CHECK... NAME.raw NAME.log`. It runs in the pipe to tee,
# so the judgement is read back from uvc.out.
capture()
{
    name=$1 fmt=$2 count=$3
    shift 3
    say "stream: $name: $count frames of $fmt"
    # shellcheck disable=SC2024 # the log is the user's, written by this shell
    if ! sudo v4l2-ctl -d "$dev" --set-fmt-video="$fmt" --stream-mmap --stream-count="$count" \
        --stream-to="/tmp/$name.raw" --verbose > "/tmp/$name.log" 2>&1; then
        say "failed: v4l2-ctl: $name"
        tail -n 20 "/tmp/$name.log"
        return 0
    fi
    python3 /tmp/frames.py stream "$@" "/tmp/$name.raw" "/tmp/$name.log" | sed "s/^/uvc: $name: /"
}

{
    capture bad width=640,height=480,pixelformat=YUYV 30 -b "$bad" yuyv 640 480
    capture yuyv width=640,height=480,pixelformat=YUYV 120 yuyv 640 480
    capture mjpeg width=1280,height=720,pixelformat=MJPG 120 mjpeg
} | tee /tmp/uvc.out
sudo dmesg | grep -i -E 'uvc' | tail -n 20 || true
status=0
for name in bad yuyv mjpeg; do
    grep -q "^uvc: $name: stream: result: pass" /tmp/uvc.out || status=1
done
say "result: $([ "$status" -eq 0 ] && echo pass || echo fail)"
exit "$status"
