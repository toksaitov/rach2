#!/bin/sh
# gpu.sh KERNEL NAME: the Intel driver on its fake chip, QEMU's edu device, in
# a desktop-check guest under KERNEL: its three probes, whose hangs the
# driver's thread ki915 finds and resets, two of them at once, and the holds of
# the big lock by that thread and by GEM_CLOSE; into $W/i/NAME. PROBES has the built probes.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
P=${PROBES:-$T/build/x86_64/tests}
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}" RACH2_DESKTOP_SEAT=none
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-4G}" RACH2_DESKTOP_DEVICES="-device edu"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
r start rach2.i915fake || exit 1
for p in i915gemprobe i915execprobe i915resetprobe; do
    r ssh "cat > /$p; chmod 755 /$p" < "$P/$p"
done
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null; ls /dev/dri
echo 0 > /sys/kernel/debug/bkl/calls
/i915gemprobe 2>&1 | tail -2; /i915execprobe 2>&1 | tail -2; /i915resetprobe 2>&1 | tail -3
/i915execprobe > /tmp/a 2>&1 & /i915gemprobe > /tmp/b 2>&1; wait; tail -qn 1 /tmp/a /tmp/b
grep ' ki915\|0x40086409' /sys/kernel/debug/bkl/calls; ps -eo pid,comm,time | grep ki915
dmesg | grep -i 'i915\|lockdep\|inversion\|panic' | tail -${LINES_KEPT:-14}" < /dev/null | tr -d '\r' > "$d/all"
cat "$d/all"
