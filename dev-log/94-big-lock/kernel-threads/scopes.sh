#!/bin/sh
# scopes.sh KERNEL NAME: 40 programs started in a scope of systemd's each, as a
# desktop starts one, half of them past the scope's memory.max, in a
# desktop-check guest under KERNEL; then the control groups left, and the holds
# of the big lock by the kernel's threads; into $W/i/NAME.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}" RACH2_DESKTOP_SEAT=none
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-4G}"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
r start || exit 1
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null
cat /sys/fs/cgroup/cgroup.stat; echo 0 > /sys/kernel/debug/bkl/calls
i=0; while [ \$i -lt 20 ]; do
  systemd-run -q --scope -p MemoryMax=64M true &
  systemd-run -q --scope -p MemoryMax=16M -p MemorySwapMax=0 awk 'BEGIN { for (i = 0; i < 400000; i++) a[i] = sprintf(\"%200d\", i); print \"NOT ENDED\" }' 2> /dev/null &
  i=\$((i + 1)); [ \$((i % 5)) = 0 ] && wait; done; wait; sleep 1
cat /sys/fs/cgroup/cgroup.stat
grep '^kthread' /sys/kernel/debug/bkl/calls
dmesg | grep -c 'reason memory.max'; dmesg | grep -i 'lockdep\|inversion\|panic' | head" < /dev/null 2>&1 | tr -d '\r' > "$d/all"
cat "$d/all"
