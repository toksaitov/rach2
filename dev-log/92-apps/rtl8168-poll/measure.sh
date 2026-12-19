#!/bin/sh
# measure.sh LABEL: one run of the stall load on the Lenovo, with a ping over
# Tailscale from here, a ping over the LAN from the Lenovo, two 64 MiB
# transfers and a flood ping during the hold, and bkl/trace intervals; the
# readings go to build/tmp/6620-trial/LABEL. Stops the load at once when a
# session other than root's or the greeter's appears on the Lenovo.

set -u
T=${T:-build/tmp/6620-trial} # holds L and the built stall-load
L=$T/L
R=$T/$1
D=/data/trial/6620
mkdir -p "$R" || exit 1

log() { echo "$(date -u +%H:%M:%S) $*" | tee -a "$R/steps.log"; }

# owner: exit 0 when someone other than root or the greeter has a session.
owner()
{
    s=$(timeout 30 "$L" "loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'")
    [ -n "$s" ] && { log "owner session: $s"; return 0; }
    return 1
}

stop_all()
{
    log "stopping: $1"
    timeout 30 "$L" "[ -f $D/load.pid ] && kill -KILL -- -\$(cat $D/load.pid); [ -f $D/ping-lan.pid ] && kill \$(cat $D/ping-lan.pid)"
    [ -n "${tsping:-}" ] && kill "$tsping"
    exit 1
}

owner && stop_all "owner connected before the start"
timeout 30 "$L" "[ ! -e $D/load ] && [ ! -e /sys/fs/cgroup/6620-low ] && [ ! -e /sys/fs/cgroup/6620-high ] && [ ! -e /sys/fs/cgroup/6620-load ]" ||
    { log "refused: a load directory or group exists"; exit 1; }
want=$(sha256sum "$T/stall-load" | cut -d' ' -f1)
have=$(timeout 30 "$L" "sha256sum $D/stall-load 2>/dev/null | cut -d' ' -f1")
if [ "$have" != "$want" ]; then
    timeout 60 "$L" "mkdir -p -m 0755 $D && chown root:root $D && cat > $D/stall-load && chmod 0755 $D/stall-load" < "$T/stall-load"
    have=$(timeout 30 "$L" "sha256sum $D/stall-load | cut -d' ' -f1")
    [ "$have" = "$want" ] || { log "staged load's hash $have is not $want"; exit 1; }
fi
log "load staged, sha256 $have"

timeout 60 "$L" "mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
cat /proc/cmdline; uname -a; cat /etc/rach2/release; cat /proc/meminfo /proc/swaps; df -k /data
cat /proc/interrupts; cat /proc/stat; cat /sys/kernel/debug/bkl/calls; cat /proc/net/dev
dmesg | grep -i rtl8168; ps -eo pid,comm | grep -w krtl8168" > "$R/pre.txt" 2>&1
vector=$(sed -n 's/^ *\([0-9]*\):.*rtl8168$/\1/p' "$R/pre.txt" | head -1)
ktid=$(awk '$2 == "krtl8168" { print $1 }' "$R/pre.txt" | head -1)
log "vector ${vector:-none} krtl8168 ${ktid:-none}"

timeout 30 "$L" "echo 1 > /proc/sys/kernel/lock_stat; echo 0 > /sys/kernel/debug/bkl/calls; echo 0 > /sys/kernel/debug/bkl/long
peer=\$(sed -n 's/.*netconsole=[^ ]*,6666@\([0-9.]*\)\/.*/\1/p' /proc/cmdline | tail -1)
cd $D; setsid nohup ping -D -i 0.2 -w 1200 -I eth0 \$peer > ping-lan.log 2>&1 < /dev/null & echo \$! > $D/ping-lan.pid"
ping -D -i 0.2 -w 1200 "$RACH2_MACHINE_ADDRESS" > "$R/ping-ts.log" 2>&1 &
tsping=$!
log "pings started"
sleep 5

timeout 30 "$L" "cd $D; setsid nohup sh -c 'echo -1000 > /proc/self/oom_score_adj; exec ./stall-load run' > load.log 2>&1 < /dev/null & echo \$! > $D/load.pid"
log "load started"

# wait_for TEXT LIMIT: copy the load's log here every 3 s until it holds TEXT.
wait_for()
{
    n=0
    while [ "$n" -lt "$2" ]; do
        timeout 20 "$L" "cat $D/load.log" > "$R/load.log.new" 2>/dev/null && mv "$R/load.log.new" "$R/load.log"
        grep -q "$1" "$R/load.log" 2>/dev/null && return 0
        grep -q -e 'failed' -e 'died before' "$R/load.log" 2>/dev/null && { log "load failed"; return 1; }
        owner && stop_all "owner connected"
        sleep 3
        n=$((n + 3))
    done
    log "no '$1' in $2 s"
    return 1
}

# trace N: one 2 s interval of bkl/trace, fetched and cleared.
trace()
{
    timeout 30 "$L" "echo start > /sys/kernel/debug/bkl/trace; sleep 2; echo stop > /sys/kernel/debug/bkl/trace"
    timeout 60 "$L" "cat /sys/kernel/debug/bkl/trace" > "$R/trace$1.bin"
    timeout 30 "$L" "echo clear > /sys/kernel/debug/bkl/trace"
    log "trace $1: $(python3 -I "$(dirname "$0")/trace.py" "$R/trace$1.bin" "${vector:--1}" "${ktid:-0}" | tr '\n' ';')"
}

wait_for 'phase hold' 1200 || stop_all "the hold never began"
log "hold began"
trace 1
s=$(date +%s.%N)
(timeout 60 "$L" -o Compression=no 'dd if=/dev/zero bs=1048576 count=16 2>/dev/null' | wc -c > "$R/download.bytes"; date +%s.%N > "$R/download.end") &
j=$!
sleep 1
trace 2
wait "$j"
log "download: $(cat "$R/download.bytes") bytes in $(echo "$(cat "$R/download.end") - $s" | bc) s"
s=$(date +%s.%N)
(dd if=/dev/zero bs=1048576 count=16 2>/dev/null | timeout 60 "$L" -o Compression=no 'dd of=/dev/null bs=1048576 2>&1 | tail -1' > "$R/upload.out"; date +%s.%N > "$R/upload.end") &
j=$!
sleep 1
trace 3
wait "$j"
log "upload: $(cat "$R/upload.out"); $(echo "$(cat "$R/upload.end") - $s" | bc) s"
owner && stop_all "owner connected"
(timeout 30 "$L" "peer=\$(sed -n 's/.*netconsole=[^ ]*,6666@\([0-9.]*\)\/.*/\1/p' /proc/cmdline | tail -1); ping -q -f -w 8 -s 1400 -I eth0 \$peer | tail -2" > "$R/flood.out") &
j=$!
sleep 1
trace 4
wait "$j"
log "flood: $(tr '\n' ';' < "$R/flood.out")"
grep -q 'phase readings' "$R/load.log" || trace 5
wait_for 'load stopped' 400 || stop_all "the load did not stop"
log "load stopped"

timeout 60 "$L" "kill \$(cat $D/ping-lan.pid); cat /sys/kernel/debug/bkl/calls; echo ==long; cat /sys/kernel/debug/bkl/long
echo ==tick; cat /sys/kernel/debug/bkl/tick; echo ==lockwait; cat /proc/fs/lockwait; echo ==stat; cat /proc/stat
echo ==interrupts; cat /proc/interrupts; echo ==netdev; cat /proc/net/dev; echo ==dmesg; dmesg | tail -60" > "$R/post.txt" 2>&1
kill "$tsping"
timeout 60 "$L" "cat $D/ping-lan.log" > "$R/ping-lan.log"
timeout 60 "$L" "rmdir /sys/fs/cgroup/6620-low /sys/fs/cgroup/6620-high /sys/fs/cgroup/6620-load; rm -rf $D/load $D/load.pid $D/ping-lan.pid $D/ping-lan.log $D/load.log; ls -la $D"
log "cleaned"
