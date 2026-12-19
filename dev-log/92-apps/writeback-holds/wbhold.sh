#!/bin/sh
# wbhold.sh RUN: on the Lenovo, write 1 GiB to /data and sync it beside a 25 s
# flood ping, with the big lock's long holds drained every second, its
# profile, and a trace of the writeback thread's holds; results under RUN.
set -u
T=${T:-build/tmp/6626/lenovo} # holds L
L=$T/L
D=/data/trial/6626
R=$T/$1
mkdir -p "$R"
owner() { timeout 30 "$L" "loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'"; }
s=$(owner)
[ -z "$s" ] || { echo "wbhold: owner session: $s"; exit 1; }
timeout 60 "$L" "set -e; mkdir -p $D; cd /sys/kernel/debug/bkl
wb=\$(for p in /proc/[0-9]*; do [ \"\$(cat \$p/comm 2>/dev/null)\" = writeback ] && echo \${p#/proc/}; done | head -1)
echo \$wb > $D/wb.pid
echo clear > trace 2>/dev/null || true
echo 0 > calls; echo 0 > long; echo lock > profile; echo start \$wb > trace
cd $D
setsid nohup sh -c 'while :; do printf \"== %s\\n\" \$(date +%s.%N); cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; grep eth0 /proc/net/dev; sleep 1; done' > long.log 2>&1 < /dev/null & echo \$! > long.pid
setsid nohup sh -c 'dd if=/dev/zero of=$D/w bs=1048576 count=1024 2>&1; sync; echo synced' > writer.log 2>&1 < /dev/null & echo \$! > writer.pid
echo started writeback pid \$wb"
timeout 40 "$L" 'peer=$(sed -n "s/.*netconsole=[^ ]*,6666@\([0-9.]*\)\/.*/\1/p" /proc/cmdline | tail -1); ping -q -f -w 25 -s 1400 -I eth0 $peer | tail -2' > "$R/flood.out"
echo "flood: $(tr '\n' ';' < "$R/flood.out")"
s=$(owner)
[ -z "$s" ] || echo "wbhold: owner session appeared: $s"
timeout 180 "$L" "while ! grep -q synced $D/writer.log; do o=\$(loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'); if [ -n \"\$o\" ]; then echo owner: \$o; kill \$(cat $D/writer.pid); break; fi; sleep 1; done; cat $D/writer.log; sleep 2; kill \$(cat $D/long.pid); echo stop > /sys/kernel/debug/bkl/trace"
timeout 60 "$L" "cat $D/long.log" > "$R/long.log"
timeout 60 "$L" "cat /sys/kernel/debug/bkl/trace" > "$R/trace.bin"
timeout 60 "$L" "cat /sys/kernel/debug/bkl/profile" > "$R/profile.txt"
timeout 60 "$L" "cat /sys/kernel/debug/bkl/calls; cat $D/wb.pid; cat /proc/disk; free -m" > "$R/post.txt"
timeout 60 "$L" "echo clear > /sys/kernel/debug/bkl/trace; rm -f $D/w $D/long.log $D/long.pid $D/writer.log $D/writer.pid $D/wb.pid; rmdir $D; rmdir /data/trial 2>/dev/null; ls /data/trial 2>&1"
ls -la "$R"
