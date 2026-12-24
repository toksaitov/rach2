#!/bin/sh
# idle.sh KERNEL NAME [SECONDS]: the holds of the big lock while the desktop-check
# disk stands at its login window under KERNEL and nobody uses it, into
# $W/i/NAME: calls, tick and wakes, 60 s of it without SECONDS. TREE has the
# built disk and its keys; WORDS go to the kernel's line.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
n=${3:-60}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-4G}"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
# shellcheck disable=SC2086
r start $WORDS || exit 1
# One shell reads it all, so that no login falls into the time measured.
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null; sleep 20
cd /sys/kernel/debug/bkl; echo 0 > tick; echo 0 > calls; sleep $n
cat tick > /tmp/tick; cat calls > /tmp/calls
cat /tmp/calls; echo ==tick; cat /tmp/tick" < /dev/null | tr -d '\r' > "$d/all"
sed '/^==tick/,$d' "$d/all" > "$d/calls"
sed '1,/^==tick/d' "$d/all" > "$d/tick"
echo "idle: $2: $(wc -l < "$d/calls") lines of calls"
