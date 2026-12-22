#!/bin/sh
# run.sh: the guest's init script of draw-wait: swap on, the drawer beside the
# load the command line names, `gem=probe` for i915gemprobe's memory row or
# `gem=SECONDS,MIB` for gemforce, the kernel's counts, and power off.
B=/bin/busybox
[ -e /dev/disk0p1 ] && { $B swapon /dev/disk0p1 || echo "RUN: swapon failed"; }
$B mount -t debugfs none /sys/kernel/debug 2>/dev/null
F=$($B ls /sys/kernel/debug/dri/*/i915_gem_objects | $B head -1)
A=$($B sed -n 's/.*gem=\([^ ]*\).*/\1/p' /proc/cmdline)
/drawer 300 & D=$!
$B sleep 1
case $A in
probe) /i915gemprobe memory; echo "RUN: probe exit $?" ;;
*) /gemforce ${A%,*} ${A#*,}; echo "RUN: gemforce exit $?" ;;
esac
kill -TERM $D; wait $D; echo "RUN: drawer exit $?"
$B grep 'page refusals' $F
$B grep 'pswpout\|oom_kill ' /proc/vmstat
$B poweroff -f
