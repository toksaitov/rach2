#!/bin/bash
#
# wsl-kept-copy-in-memory.sh: have a kept build copy of the release on the
# testing host build into memory.
#
# Usage: ssh testing 'wsl.exe -u root -- bash -s' on|off|size \
#            [prepare|release] < tools/flow/wsl-kept-copy-in-memory.sh
#
# The copy is `prepare`, or `release` as the second argument, in which
# release.sh builds. Its build/ stays on the disk and is only read; a layer in
# /dev/shm over it takes every write, at the same path. A restart of WSL drops
# the layer and leaves the copy as it was: run it again, for each copy, before
# the copy builds.

set -eu
N=${2:-prepare}
case $N in
    prepare) L=/dev/shm/kept-copy ;;
    release) L=/dev/shm/release-copy ;;
    *) echo "copy: $N" >&2; exit 2 ;;
esac
B=/home/testing/rach2/build/worktrees/$N/build
case ${1:-} in
    on)
        ! mountpoint -q "$B" || { echo "on already"; exit 0; }
        for p in /proc/[0-9]*; do
            case $(readlink "$p/cwd" 2> /dev/null) in
                /home/testing/rach2/build/worktrees/$N*)
                    echo "${p#/proc/} works in the copy"
                    exit 1 ;;
            esac
        done
        mkdir -p "$L/up" "$L/work"
        chown --reference="$B" "$L/up"
        chmod --reference="$B" "$L/up"
        mount -t overlay kept-copy -o "lowerdir=$B,upperdir=$L/up,workdir=$L/work,redirect_dir=on,metacopy=on,xino=auto" "$B"
        mount | grep kept-copy
        ;;
    off) umount "$B"; echo "off; the layer stays in $L/up" ;;
    size) du -sh "$L/up" ;;
    *) echo "usage: wsl-kept-copy-in-memory.sh on|off|size [prepare|release]" >&2; exit 2 ;;
esac
