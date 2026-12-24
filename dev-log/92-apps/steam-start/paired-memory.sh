#!/bin/sh
# paired-memory.sh: alternate disk and tmpfs starts in the same throwaway home.
#
# Run as root in the disposable guest, after the first Steam start and with
# desk.sh's desktop still up. `up` copies the runtime once. `disk TAG` starts
# Steam with the disk's runtime; `memory TAG` binds the copy over it just for
# this start. Both retain their own old temporary tree. `down` discards the
# copy once no Steam process runs. The host records its load before each
# start. PYTHON names the guest's Python if it is not on PATH.
set -eu
cd /data/bench
py=${PYTHON:-python3}
home=/home/startbench
runtime=$home/.local/share/Steam/steamrt64/pv-runtime/steam-runtime-steamrt
memory=$home/.cache/pv-6872-pair

case $1 in
up)
    made= mounted=
    trap 'if [ "$mounted" ]; then umount "$memory"; fi; if [ "$made" ]; then rmdir "$memory"; fi' EXIT
    trap 'exit 130' HUP INT TERM
    mkdir "$memory"
    made=1
    mount -t tmpfs -o size=2G,mode=0700 tmpfs "$memory"
    mounted=1
    chown startbench:users "$memory"
    mkdir "$memory/runtime"
    then=$(date +%s)
    cp -a "$runtime/." "$memory/runtime/"
    echo "runtime copy: $(($(date +%s)-then)) s"
    df -B1 "$memory"
    df -i "$memory"
    trap - EXIT HUP INT TERM
    ;;
disk)
    "$py" start.py -w 60 -s 8 -t 'Sign in' "$2" steam
    ;;
memory)
    mount --bind "$memory/runtime" "$runtime"
    trap 'umount "$runtime"' EXIT
    trap 'exit 130' HUP INT TERM
    "$py" start.py -w 60 -s 8 -t 'Sign in' "$2" steam
    df -B1 "$memory"
    df -i "$memory"
    ls -d "$memory/runtime/var"/tmp-*
    ;;
down)
    umount "$memory"
    rmdir "$memory"
    ;;
*) exit 2 ;;
esac
