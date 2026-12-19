#!/bin/sh
# measure.sh LABEL: one run of the stall load on the Lenovo with its USB
# readers, which read the SanDisk stick with O_DIRECT and take the USB
# keyboard's presses, and bkl/trace intervals during the hold; the readings
# go to build/tmp/6621-trial/LABEL. Stops the load at once when a session
# other than root's or the greeter's appears on the Lenovo.

set -u
T=${T:-build/tmp/6621-trial} # holds the built stall-load
L=$(dirname "$0")/L
R=$T/$1
D=/data/trial/6621
STICK_SECTORS=120164352 # the SanDisk 3.2Gen1's 61524148224 bytes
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
    timeout 30 "$L" "[ -f $D/load.pid ] && kill -KILL -- -\$(cat $D/load.pid)"
    exit 1
}

owner && stop_all "owner connected before the start"
timeout 30 "$L" "[ ! -e $D/load ] && [ ! -e /sys/fs/cgroup/6621-low ] && [ ! -e /sys/fs/cgroup/6621-high ] && [ ! -e /sys/fs/cgroup/6621-load ]" ||
    { log "refused: a load directory or group exists"; exit 1; }
want=$(sha256sum "$T/stall-load" | cut -d' ' -f1)
have=$(timeout 30 "$L" "sha256sum $D/stall-load 2>/dev/null | cut -d' ' -f1")
if [ "$have" != "$want" ]; then
    timeout 60 "$L" "mkdir -p -m 0755 $D && chown root:root $D && cat > $D/stall-load && chmod 0755 $D/stall-load" < "$T/stall-load"
    have=$(timeout 30 "$L" "sha256sum $D/stall-load | cut -d' ' -f1")
    [ "$have" = "$want" ] || { log "staged load's hash $have is not $want"; exit 1; }
fi
log "load staged, sha256 $have"

# The stick by its size, read only: the load opens $D/stick.
stick=$(timeout 30 "$L" "for d in /sys/block/*; do [ \"\$(cat \$d/size 2>/dev/null)\" = $STICK_SECTORS ] && echo \${d##*/}; done" | head -1)
[ -n "$stick" ] || { log "refused: no disk of $STICK_SECTORS sectors"; exit 1; }
timeout 30 "$L" "[ -b /dev/$stick ] && ln -sfn /dev/$stick $D/stick" || { log "refused: /dev/$stick is no block device"; exit 1; }
log "stick /dev/$stick"

timeout 60 "$L" "mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
cat /proc/cmdline; uname -a; cat /etc/rach2/release; cat /proc/meminfo /proc/swaps; df -k /data
cat /proc/usb; ls -l /dev/input; cat /proc/interrupts; cat /proc/stat; cat /sys/kernel/debug/bkl/calls
echo ==pump; cat /sys/kernel/debug/usb/pump; dmesg | grep -e usb -e xhci; ps -eo pid,comm | grep -w kusbd" > "$R/pre.txt" 2>&1
grep -q 'keyboard' "$R/pre.txt" || { log "refused: /proc/usb lists no keyboard, which the key reader waits for"; exit 1; }
vector=$(sed -n 's/^ *\([0-9]*\):.*xhci$/\1/p' "$R/pre.txt" | head -1)
ktid=$(awk '$2 == "kusbd" { print $1 }' "$R/pre.txt" | head -1)
log "vector ${vector:-none} kusbd ${ktid:-none}"

timeout 30 "$L" "echo 0 > /sys/kernel/debug/bkl/calls; echo 0 > /sys/kernel/debug/bkl/long"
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
    log "trace $1: $(python3 -I "$(dirname "$0")/../rtl8168-poll/trace.py" "$R/trace$1.bin" "${vector:--1}" "${ktid:-0}" | tr '\n' ';')"
}

wait_for 'usb ready' 1200 || stop_all "the USB readers never began"
wait_for 'phase hold' 1200 || stop_all "the hold never began"
log "hold began"
for i in 1 2 3 4; do
    owner && stop_all "owner connected"
    trace "$i"
    sleep 8
done
wait_for 'load stopped' 400 || stop_all "the load did not stop"
log "load stopped"
log "$(grep -e '^.*usb \(baseline\|start\|hold\)' -e 'delay_max_us' -e 'wait_max_us' -e 'hold_max_us' "$R/load.log" | tr '\n' ';')"

timeout 60 "$L" "cat /sys/kernel/debug/bkl/calls; echo ==long; cat /sys/kernel/debug/bkl/long
echo ==pump; cat /sys/kernel/debug/usb/pump; echo ==usb; cat /proc/usb; echo ==stat; cat /proc/stat
echo ==interrupts; cat /proc/interrupts; echo ==dmesg; dmesg | tail -80" > "$R/post.txt" 2>&1
timeout 60 "$L" "rmdir /sys/fs/cgroup/6621-low /sys/fs/cgroup/6621-high /sys/fs/cgroup/6621-load; rm -rf $D/load $D/load.pid $D/load.log $D/stick; ls -la $D"
log "cleaned"
