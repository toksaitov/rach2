#!/bin/sh
# flush.sh DIR: three 64 MiB uploads and a 25 s flood ping while the Lenovo
# writes 1 GiB and syncs it, with its receive drops sampled every 0.5 s and
# its writeback's long holds of the big lock.
set -u
T=${T:-build/tmp/6620-trial} # holds L and the built stall-load
L=$T/L
D=/data/trial/6620
R=$T/$1
mkdir -p "$R"
s=$(timeout 30 "$L" "loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'")
[ -z "$s" ] || { echo "flush: owner session: $s"; exit 1; }
timeout 30 "$L" "echo 0 > /sys/kernel/debug/bkl/calls; echo 0 > /sys/kernel/debug/bkl/long
cd $D; setsid nohup sh -c 'while :; do printf \"%s \" \$(date +%s.%N); grep eth0 /proc/net/dev; sleep 0.5; done' > drops.log 2>&1 < /dev/null & echo \$! > drops.pid
setsid nohup sh -c 'dd if=/dev/zero of=$D/w bs=1048576 count=1024 2>&1; sync; echo synced' > writer.log 2>&1 < /dev/null & echo \$! > writer.pid"
(timeout 40 "$L" 'peer=$(sed -n "s/.*netconsole=[^ ]*,6666@\([0-9.]*\)\/.*/\1/p" /proc/cmdline | tail -1); ping -q -f -w 25 -s 1400 -I eth0 $peer | tail -2' > "$R/flood.out") &
j=$!
for i in 1 2 3; do
    s=$(date +%s.%N)
    got=$(dd if=/dev/zero bs=1048576 count=64 2>/dev/null | timeout 60 "$L" 'dd of=/dev/null bs=1048576 2>&1 | tail -1')
    echo "upload $i: $got; $(echo "$(date +%s.%N) - $s" | bc) s"
done
wait "$j"
echo "flood: $(tr '\n' ';' < "$R/flood.out")"
timeout 120 "$L" "while ! grep -q synced $D/writer.log; do sleep 1; done; cat $D/writer.log; kill \$(cat $D/drops.pid)"
timeout 60 "$L" "cat $D/drops.log" > "$R/drops.log"
timeout 60 "$L" "grep -e krtl8168 -e '^vector 52 ' /sys/kernel/debug/bkl/calls; cat /sys/kernel/debug/bkl/long" > "$R/post.txt"
timeout 60 "$L" "rm -f $D/w $D/drops.log $D/drops.pid $D/writer.log $D/writer.pid; ls $D"
awk '{ d = $6; if (p != "" && d != p) printf "%s drops %s -> %s\n", strftime("%H:%M:%S", $1, 1), p, d; p = d } END { print "drops at the end", p }' "$R/drops.log"
grep -e krtl8168 -e '^vector 52 ' "$R/post.txt"
awk 'NR > 1 && $2 ~ /^[0-9]+$/ { printf "%d ms pid %s %s\n", $2 / 1000, $4, $5 }' "$R/post.txt" | sort -n -r | head -4
