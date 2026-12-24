#!/bin/sh
# chrome.sh KERNEL NAME: one start of Chromium on the desktop-check disk under
# KERNEL, one of count.py's, and what of it ran on files in memory under the big
# lock, into $W/c/NAME: profile, calls, page.png. TREE has the built disk and
# keys; CHROMIUM is its store path, whose missing paths are copied into the
# guest's overlay first.
W=${W:-/tmp/memory-files}
T=${TREE:?}
C=${CHROMIUM:?}
d=$W/c/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY=6G
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
say() { echo "chrome: $2: $1: $(($(date +%s) - begun)) s"; }
begun=$(date +%s)
r start || exit 1
say booted "$2"
nix-store -qR "$C" | sort > "$d/want"
r ssh 'ls -d /nix/store/*' < /dev/null | tr -d '\r' | sort > "$d/have"
comm -23 "$d/want" "$d/have" > "$d/add"
xargs tar -cf - -C / < "$d/add" 2> /dev/null | r ssh 'mount -o remount,rw /nix/store 2> /dev/null; tar -xf - -C / && sync' || exit 1
say copied "$2"
r login || exit 1
say "logged in" "$2"
sleep 5
r ssh 'mount -t debugfs none /sys/kernel/debug 2> /dev/null; echo 0 > /sys/kernel/debug/bkl/calls; echo 0 > /sys/kernel/debug/bkl/profile' < /dev/null
r app "$C/bin/chromium" --no-first-run --disable-gpu 'data:text/html,<title>ready</title><h1>files in memory</h1>' || exit 1
r ssh 'for i in $(seq 40); do sleep 1; [ "$(pgrep -fc "type=renderer")" -gt 0 ] && break; done; sleep 12
cat /sys/kernel/debug/bkl/profile > /tmp/p; cat /sys/kernel/debug/bkl/calls > /tmp/c; cat /tmp/p' < /dev/null | tr -d '\r' > "$d/profile"
r ssh 'cat /tmp/c' < /dev/null | tr -d '\r' > "$d/calls"
r ssh 'pgrep -fc chromium; ls -l /proc/$(pgrep -fo type=renderer)/fd | grep -c "memfd\|/dev/shm"; mount | grep tmpfs; journalctl --no-pager -n 20 -t app' < /dev/null | tr -d '\r' > "$d/state"
r shot "$d/page.png"
say measured "$2"
