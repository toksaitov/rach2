#!/bin/sh
# camera.sh: the Lenovo's internal camera, as the native case
# camera/easycamera of gpu.cases checks it on the release's trial boot.
#
#   camera.sh
#
# Run as root by etude-guest in the case's workspace, which holds
# tests/graphics/camera.py, the camera suite's probe. The script runs the
# probe's `lenovo` row as an account of its own, rach2-camera, which it makes
# for the run, a system account with no home whose group is `video`, the
# node's group, and removes on every exit, from a trap installed first: the
# owner's machine keeps no test account, and neither the GNU image's desktop
# user nor the native cases' test account is on its installed system. An
# account of the name that an earlier run made and could not remove, as a
# power cut leaves, is known by its comment and removed first; one of the name
# that the script did not make fails the case and stays. The script first
# requires the account to run, as su gives it, with a uid other than root's and
# the group `video`.
#
# The probe finds the Lenovo EasyCamera, 0bda:579a, by its QUERYCAP names and
# its USB parent in sysfs, never by its minor, takes 300 frames of 1280x720
# MJPG at 30 frames a second, the mode Linux's v4l2-ctl found in force on this
# machine (dev-log/88-desktops/88-8.md), and requires `sequence` without a
# gap, no empty or errored buffer, the driver's discard count, the interface's
# uvc_discarded, the same before and after, and a rate, 299 over the time from
# the first buffer's timestamp to the last's, within 5% of Linux's 29.999. The
# script then requires that the kernel logged no fault meanwhile.
#
# The capture needs no desktop session, plays no sound and draws nothing;
# the camera's light is on while it runs. The last line is `camera: result:
# pass` or `fail: why`, and the status 0 on a pass.
#
# On NixOS a case starts with a PATH that has not even id, and su gives the
# user one of /bin and /usr/bin alone, so this script and the user's shell
# take the system's programs there, and, on the new system's trial boot, those
# that the release links at /run/rach2-checks for its checks first, v4l2-ctl
# among them. On QEMU's machine, which has no camera, as in
# nix/boot/release_check.py --real, it makes the account, checks it and
# removes it, says that it leaves the capture out and passes.
set -eu

user=rach2-camera
# The comment of the account the script makes, and whether this run made it.
mark='made by camera.sh'
made=''
here=$(pwd)
path=
if [ -d /run/current-system/sw/bin ]; then
    path=/run/wrappers/bin:/run/current-system/sw/bin
    [ ! -d /run/rach2-checks/bin ] || path=/run/rach2-checks/bin:$path
    PATH=$path:$PATH
    export PATH
fi

fail()
{
    echo "camera: result: fail: $*"
    exit 1
}

# drop: remove the account the script made, once its processes have ended.
# shadow's userdel, which NixOS and the GNU root have, or BusyBox's deluser on
# a root without it; neither touches the group `video`, whose name is not the
# account's.
drop()
{
    id -u "$user" > /dev/null 2>&1 || {
        made=''
        return 0
    }
    pkill -KILL -u "$user" 2> /dev/null || :
    if command -v userdel > /dev/null; then
        userdel -f "$user" 2> /dev/null || :
    else
        /bin/busybox deluser "$user" 2> /dev/null || :
    fi
    ! id -u "$user" > /dev/null 2>&1 || return 1
    made=''
}

# cleanup: remove the account on every exit, and fail a run that leaves it.
cleanup()
{
    status=$?
    trap - EXIT
    if [ -n "$made" ] && ! drop; then
        echo "camera: result: fail: the account $user that the case made could not be removed"
        status=1
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# account: make the account for the run, after the removal of one an earlier
# run left.
account()
{
    if id -u "$user" > /dev/null 2>&1; then
        [ "$(awk -F : -v u="$user" '$1 == u { print $5 }' /etc/passwd)" = "$mark" ] ||
            fail "an account $user exists that the case did not make"
        drop || fail "the account $user that an earlier run left could not be removed"
    fi
    grep -q '^video:' /etc/group || fail "the system has no group video"
    # Before the account exists, so that the exit removes one made in part.
    made=1
    if command -v useradd > /dev/null; then
        useradd -r -M -g video -d /nonexistent -s /bin/sh -c "$mark" "$user"
    else
        /bin/busybox adduser -S -D -H -G video -h /nonexistent -s /bin/sh -g "$mark" "$user"
    fi > /dev/null || fail "the account $user could not be made"
}

# as: run the command $1 as the account, with the arguments that follow it as
# its $2 and on, and with the PATH of the trial boot's programs.
as()
{
    line=$1
    shift
    # shellcheck disable=SC2016 # the user's shell expands it
    su -s /bin/sh "$user" -c '[ -z "$1" ] || export PATH="$1"; '"$line" sh "$path" "$@"
}

[ "$(id -u)" = 0 ] || fail "run as root"
account
# shellcheck disable=SC2016 # the user's shell expands it
ids=$(as 'echo "$(id -u) $(id -gn)"') || fail "su gave no shell of $user"
case $ids in
    0\ *) fail "$user runs as root" ;;
    [0-9]*\ video) ;;
    *) fail "$user runs as '$ids', not in the group video" ;;
esac
echo "camera: account: $user, uid ${ids% *}, group video"
if [ "$(cat /sys/class/dmi/id/sys_vendor 2> /dev/null)" = QEMU ]; then
    echo "camera: left out: the capture, since QEMU's machine has no camera"
else
    [ -r camera.py ] || fail "no camera.py in the workspace"
    chmod a+rx "$here"
    chmod a+r camera.py
    last=$(dmesg | tail -n 1)
    status=0
    # shellcheck disable=SC2016 # the user's shell expands it
    as 'exec python3 -B "$2" lenovo' "$here/camera.py" > camera.out 2>&1 || status=$?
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
fi
if ! drop; then
    made=''
    fail "the account $user that the case made could not be removed"
fi
echo "camera: account: $user removed"
echo "camera: result: pass"
