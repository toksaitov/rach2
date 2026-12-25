#!/bin/sh
# guest.sh: the study's guests, an installed desktop with the GNU root beside
# it, on Rach2 or on Linux, with a disk as slow as it is asked to be.
#
# Usage: guest.sh NAME up rach2|linux [KERNEL]
#        guest.sh NAME root COMMAND     run COMMAND as root
#        guest.sh NAME put FILE...      copy FILEs to /tmp/study
#        guest.sh NAME stop
#
# READAHEAD_WORK is the directory of the study's files, build/readahead when
# it is not set: base.disk, which tests/system/systemd/mkdisk.sh wrote, linux,
# a link to what nix/reference/installed.nix builds, and a directory for each
# NAME. READAHEAD_DISK names another disk than base.disk, READAHEAD_GNU a disk
# whose first partition is the GNU root, READAHEAD_MIB the MiB a second that
# the two disks give together, 250 when it is not set, and READAHEAD_MEMORY
# the guest's memory, 8G when it is not set. `up` returns once the account
# test has its desktop.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
work=${READAHEAD_WORK:-$repo/build/readahead}
[ $# -ge 2 ] || { sed -n 's/^# Usage: /usage: /p; s/^#        guest/       guest/p' "$0" >&2; exit 2; }
name=$1 what=$2
shift 2
export RACH2_DESKTOP="$work/$name"
export RACH2_DESKTOP_MEMORY="${READAHEAD_MEMORY:-8G}"
run=$work/run-$name.sh
case $what in
    up)
        rate=$((${READAHEAD_MIB:-250} * 1048576))
        # One group of the two disks, since the LENOVO has both roots on one.
        slow="throttling.group=disk,throttling.bps-read=$rate"
        sed -e "s#^here=.*#here=$repo/tests/system/installed-desktop#" \
            -e "s#file=disk.qcow2,format=qcow2,if=virtio#&,$slow#" \
            "$repo/tests/system/installed-desktop/run.sh" > "$run"
        grep -q "$slow" "$run"
        export RACH2_DESKTOP_DEVICES="-drive file=$READAHEAD_GNU,format=raw,if=virtio,readonly=on,$slow"
        disk=${READAHEAD_DISK:-$work/base.disk}
        boot=
        if [ "$1" = linux ]; then
            export RACH2_DESKTOP_INSTALLED="$disk" RACH2_DESKTOP_LINUX="$work/linux"
            boot="rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2"
            # The login window needs Linux's terminals out of its way first.
            (until RACH2_REFERENCE_PATIENCE=5 sh "$run" ssh true < /dev/null 2> /dev/null; do
                sleep 1
            done
            sh "$run" ssh 'bash -s' < "$here/../volume-key/hide.sh") > "$work/$name.hide" 2>&1 &
            gnu=/dev/vdb1
        else
            export RACH2_DESKTOP_DISK="$disk"
            [ -z "${2:-}" ] || RACH2_DESKTOP_KERNEL=$(realpath "$2")
            [ -z "${2:-}" ] || export RACH2_DESKTOP_KERNEL
            gnu=/dev/disk1p1
        fi
        # shellcheck disable=SC2086
        sh "$run" start $boot
        sh "$run" ssh "mkdir -p /run/rach2-gnu /tmp/study
            mount -t ext2 -o ro,nosuid,nodev $gnu /run/rach2-gnu" < /dev/null
        sh "$run" login
        ;;
    root) exec sh "$run" ssh "$@" < /dev/null ;;
    put)
        for file; do
            sh "$run" ssh "cat > /tmp/study/$(basename "$file")" < "$file"
        done
        ;;
    stop) exec sh "$run" stop ;;
    *) exec sh "$0" ;;
esac
