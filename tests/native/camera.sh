#!/bin/sh
# camera.sh: the Lenovo's internal camera, as the native case
# camera/easycamera of gpu.cases checks it on the release's trial boot.
#
#   camera.sh
#
# Run as root by etude-guest in the case's workspace, which holds
# tests/graphics/camera.py, the camera suite's probe. The script runs the
# probe's `lenovo` row as the desktop user, uid 1001, whose group `video`
# has the node: the probe finds the Lenovo EasyCamera, 0bda:579a, by its
# QUERYCAP names and its USB parent in sysfs, never by its minor, takes 300
# frames of 1280x720 MJPG at 30 frames a second, the mode Linux's v4l2-ctl
# found in force on this machine (dev-log/88-desktops/88-8.md), and requires
# `sequence` without a gap, no empty or errored buffer, the driver's discard
# count, the interface's uvc_discarded, the same before and after, and a
# rate, 299 over the time from the first buffer's timestamp to the last's,
# within 5% of Linux's 29.999. The script then requires that the kernel
# logged no fault meanwhile.
#
# The capture needs no desktop session, plays no sound and draws nothing;
# the camera's light is on while it runs. The last line is `camera: result:
# pass` or `fail: why`, and the status 0 on a pass.
#
# On the new system's trial boot the release links at /run/rach2-checks the
# programs that its checks bring, v4l2-ctl among them. A case starts there
# with a PATH that has not even id, and su gives the user one of /bin and
# /usr/bin alone, so this script and the user's shell then take those programs
# and the system's. On QEMU's machine, which has no camera, as in
# nix/boot/release_check.py --real, it says that it leaves the capture out and
# passes.
set -eu

desk=desktop
here=$(pwd)
path=
if [ -d /run/rach2-checks/bin ]; then
    path=/run/rach2-checks/bin:/run/wrappers/bin:/run/current-system/sw/bin
    PATH=$path:$PATH
    export PATH
fi

fail()
{
    echo "camera: result: fail: $*"
    exit 1
}

[ "$(id -u)" = 0 ] || fail "run as root"
if [ "$(cat /sys/class/dmi/id/sys_vendor 2> /dev/null)" = QEMU ]; then
    echo "camera: left out: the capture, since QEMU's machine has no camera"
    echo "camera: result: pass"
    exit 0
fi
id -u "$desk" > /dev/null 2>&1 || fail "no account $desk"
[ -r camera.py ] || fail "no camera.py in the workspace"
chmod a+rx "$here"
chmod a+r camera.py
last=$(dmesg | tail -n 1)
status=0
# shellcheck disable=SC2016 # the user's shell expands it
su -s /bin/sh "$desk" -c '[ -z "$1" ] || export PATH="$1"; exec python3 -B "$2" lenovo' \
    sh "$path" "$here/camera.py" > camera.out 2>&1 || status=$?
cat camera.out
dmesg | awk -v last="$last" '$0 == last { n = 0; next } { line[++n] = $0 }
    END { for (i = 1; i <= n; i++) print line[i] }' > camera.log
grep -E 'uvc|v4l2|usb|xhci' camera.log | tail -n 20 | sed 's/^/camera: kernel: /' || :
[ "$status" = 0 ] || fail "the probe exited $status: $(tail -n 1 camera.out)"
grep -qx 'camera: result: lenovo' camera.out || fail "the probe printed no result for its lenovo row"
grep -q '^camera: lenovo: ' camera.out || fail "the probe printed no figures"
if grep -q 'vm: fault: ' camera.log; then
    fail "the kernel logged a fault: $(grep 'vm: fault: ' camera.log | head -n 1)"
fi
echo "camera: result: pass"
