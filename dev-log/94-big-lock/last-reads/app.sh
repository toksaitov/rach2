#!/bin/sh
# app.sh prepare | app.sh KERNEL NAME SECONDS COMMAND...: a start of an application
# in the desktop-check system. `prepare` copies the store paths of $APPS into an
# overlay, $W/apps; a run starts from a copy of it under KERNEL, one of sites.py's,
# starts COMMAND in the desktop and leaves $W/c/NAME/{tick,calls,page}N, and in
# boot what the system did until then.
W=${W:-/tmp/last-reads}
T=${TREE:-$(git -C "$(dirname "$0")" rev-parse --show-toplevel)}
export RACH2_DESKTOP_DISK="$T/build/nix/desktop-check.disk" RACH2_DESKTOP_MEMORY=${MEM:-8G}
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
begun=$(date +%s)
say() { echo "app: $name: $1: $(($(date +%s) - begun)) s"; }
if [ "$1" = prepare ]; then
    name=apps; d=$W/apps; mkdir -p "$d"
    export RACH2_DESKTOP="$d" RACH2_DESKTOP_KERNEL="$W/k/base64" RACH2_DESKTOP_SEAT=none
    trap '[ -s "$d/pid" ] && kill "$(cat "$d/pid")" 2> /dev/null' EXIT
    r start || exit 1
    say booted
    # shellcheck disable=SC2086
    nix-store -qR $APPS | sort > "$d/want"
    r ssh 'ls -d /nix/store/*' < /dev/null | tr -d '\r' | sort > "$d/have"
    comm -23 "$d/want" "$d/have" > "$d/add"
    xargs tar -cf - -C / < "$d/add" 2> /dev/null |
        r ssh 'mount -o remount,rw /nix/store 2> /dev/null; tar -xf - -C / && sync; df -h /nix/store | tail -n 1' || exit 1
    say copied
    r stop
    say stopped
    exit
fi
kernel=$1 name=$2 secs=$3
shift 3
d=$W/c/$name
rm -rf "$d"; mkdir -p "$d/desk"
cp "$W/apps/disk.qcow2" "$W/apps/backing" "$W/apps/key" "$d/desk/"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_KERNEL="$kernel"
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
r start > "$d/start" 2>&1 || { cat "$d/start"; exit 1; }
say booted
r login || exit 1
say "logged in"
sleep 4
runs=${RUNS:-2}
n=1
while [ $n -le "$runs" ]; do
    [ $n != 1 ] || r ssh 'mount -t debugfs none /sys/kernel/debug 2> /dev/null; cat /sys/kernel/debug/bkl/tick' < /dev/null | tr -d '\r' > "$d/boot"
    r ssh 'mount -t debugfs none /sys/kernel/debug 2> /dev/null; echo 0 > /sys/kernel/debug/bkl/calls; echo 0 > /sys/kernel/debug/bkl/tick' < /dev/null
    r app "$@" || exit 1
    r ssh "sleep $secs; cat /sys/kernel/debug/bkl/tick > /tmp/p; cat /sys/kernel/debug/bkl/calls > /tmp/c; cat /tmp/p" < /dev/null | tr -d '\r' > "$d/tick$n"
    r ssh 'cat /tmp/c' < /dev/null | tr -d '\r' > "$d/calls$n"
    r shot "$d/page$n.png"
    say "run $n"
    r ssh "pkill -u test -f '$KILL'; sleep 3" < /dev/null
    n=$((n + 1))
done
