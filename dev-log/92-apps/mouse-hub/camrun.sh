#!/bin/sh
# camrun.sh SYSTEM LABEL SECONDS MIB: one run of camload on the Lenovo, its
# camera streamed at 30 frames a second, its USB input devices held open and
# a file of MIB MiB written again and again, for SECONDS; the readings go to
# build/tmp/6638/LABEL. SYSTEM is `rach2`, reached over Tailscale through
# ../xhci-thread/L, with its scratch in /data/trial/6638, or `debian`, p5's
# Debian, reached from the Mac through tools/lenovo/debian-ref/mac.sh, with
# its scratch in /var/tmp/6638. On Debian the run also sets the USB devices'
# power/control to `on` for its length, so that Linux polls the keyboard and
# the mouse without pause as Rach2 does, records USB traffic other than
# isochronous with usbmon, and reads the controller's slot and endpoint
# contexts from debugfs before and after. With STOP=1 the run ends 20 s
# after the first time a hub port's device leaves. On Rach2 the kernel's USB
# and hub lines go to usb.txt as they come, since the lines of reclaim can
# overrun the kernel's ring before the run ends. It stops at once, and
# removes what it started, when a session of the owner's appears.
# CAMRUN_SSH, when set, is the command that runs a command on the system in
# place of the two above, for a rehearsal in a guest.

set -u
[ $# -eq 4 ] || { echo 'usage: camrun.sh rach2|debian LABEL SECONDS MIB' >&2; exit 2; }
H=$(dirname "$0")
SYSTEM=$1 SECONDS_=$3 MIB=$4
T=build/tmp/6638
R=$T/$2
case $SYSTEM in
rach2)
    D=/data/trial/6638
    run() { timeout "$1" ${CAMRUN_SSH:-sh "$H/../xhci-thread/L"} "$2"; }
    owner_cmd="loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'"
    gone='hub: device [0-9]* port [0-9]*: connection change'
    ;;
debian)
    D=/var/tmp/6638
    run() { timeout "$1" ${CAMRUN_SSH:-sh tools/lenovo/debian-ref/mac.sh sh} "$2"; }
    owner_cmd="loginctl list-sessions --no-legend | awk '\$3 != \"root\" || (\$4 != \"-\" && \$4 != \"\")'"
    gone='USB disconnect'
    ;;
*) echo "camrun.sh: no system $SYSTEM" >&2; exit 2 ;;
esac
mkdir -p "$R" || exit 1

log() { echo "$(date -u +%H:%M:%S) $*" | tee -a "$R/steps.log"; }

owner()
{
    s=$(run 30 "$owner_cmd")
    [ -n "$s" ] && { log "owner session: $s"; return 0; }
    return 1
}

finish()
{
    [ -z "${follow:-}" ] || kill "$follow" 2>/dev/null
    run 30 "[ -f $D/camload.pid ] && kill -TERM -- -\$(cat $D/camload.pid); sleep 2; [ -f $D/usbmon.pid ] && kill -- -\$(cat $D/usbmon.pid); true"
    run 60 "cat $D/camload.log" > "$R/camload.log" 2>&1
    run 60 dmesg > "$R/dmesg.txt" 2>&1
    if [ "$SYSTEM" = debian ]; then
        run 60 "cat /sys/kernel/debug/usb/xhci/*/devices/*/slot-context /sys/kernel/debug/usb/xhci/*/devices/*/ep-context" > "$R/contexts-after.txt" 2>&1
        run 120 "cat $D/usbmon.txt" > "$R/usbmon.txt" 2>&1
        run 30 "while read p v; do echo \$v > \$p; done < $D/power.txt"
    fi
    run 60 "rm -f $D/camload.pid $D/camload.log $D/camload.[0-9]* $D/usbmon.pid $D/usbmon.txt $D/power.txt; ls -la $D"
    log "${1:-ended}"
}

stop_all()
{
    log "stopping: $1"
    finish "stopped"
    exit 1
}

owner && { log "owner connected before the start"; exit 1; }
run 30 "[ ! -e $D/camload.pid ]" || { log "refused: a run's pid file is in $D"; exit 1; }
want=$(sha256sum "$T/camload" | cut -d' ' -f1)
have=$(run 30 "sha256sum $D/camload 2>/dev/null | cut -d' ' -f1")
if [ "$have" != "$want" ]; then
    run 60 "mkdir -p -m 0755 $D && chown root:root $D && cat > $D/camload && chmod 0755 $D/camload" < "$T/camload"
    have=$(run 30 "sha256sum $D/camload | cut -d' ' -f1")
    [ "$have" = "$want" ] || { log "staged camload's hash $have is not $want"; exit 1; }
fi
log "camload staged, sha256 $have"
run 30 "[ -c /dev/video0 ] && ! ls -l /proc/[0-9]*/fd 2>/dev/null | grep -q ' /dev/video0\$'" ||
    { log "refused: no /dev/video0, or a program holds it"; exit 1; }

run 60 "uname -a; cat /proc/cmdline; df -k $D; cat /proc/meminfo | head -3
for d in /sys/bus/usb/devices/*; do [ -f \$d/idVendor ] && echo \"\$d \$(cat \$d/idVendor):\$(cat \$d/idProduct) speed \$(cat \$d/speed 2>/dev/null) power \$(cat \$d/power/control 2>/dev/null)\"; done
cat /proc/usb 2>/dev/null; ls -l /dev/input" > "$R/pre.txt" 2>&1
if [ "$SYSTEM" = debian ]; then
    run 60 "mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
cat /sys/kernel/debug/usb/xhci/*/devices/*/slot-context /sys/kernel/debug/usb/xhci/*/devices/*/ep-context" > "$R/contexts-before.txt" 2>&1
    run 30 "for p in /sys/bus/usb/devices/*/power/control; do echo \$p \$(cat \$p); done > $D/power.txt; for p in /sys/bus/usb/devices/*/power/control; do echo on > \$p; done"
    run 30 "modprobe usbmon && cd $D || exit 1; setsid nohup sh -c 'cat /sys/kernel/debug/usb/usbmon/0u | grep --line-buffered -v \" Z[io]:\" > usbmon.txt' > /dev/null 2>&1 < /dev/null & echo \$! > $D/usbmon.pid" ||
        stop_all "usbmon would not start"
fi
if [ "$SYSTEM" = rach2 ]; then
    ${CAMRUN_SSH:-sh "$H/../xhci-thread/L"} 'dmesg -w | grep --line-buffered -e usb -e hub' > "$R/usb.txt" 2>&1 &
    follow=$!
fi
run 30 "cd $D || exit 1; setsid nohup ./camload $SECONDS_ $D $MIB > camload.log 2>&1 < /dev/null & echo \$! > $D/camload.pid"
log "camload started: $SECONDS_ s, $MIB MiB files"

# left: print the kernel's lines of a device that left its hub port after
# the uptime `start`, which the log stamps as [SECONDS] after any level.
left() { run 30 dmesg | awk -F'[][]' -v start="$start" -v re="$gone" '$0 ~ re && $2 + 0 > start + 0'; }
start=$(run 30 "cat /proc/uptime" | cut -d' ' -f1)
n=0 dropped=
while [ "$n" -lt $((SECONDS_ + 60)) ]; do
    sleep 10
    n=$((n + 10))
    owner && stop_all "owner connected"
    run 30 "cat $D/camload.log" > "$R/camload.log.new" 2>/dev/null && mv "$R/camload.log.new" "$R/camload.log"
    grep -q 'camload: .*: end after' "$R/camload.log" && break
    if [ -z "$dropped" ] && [ -n "$(left)" ]; then
        dropped=$n
        log "a hub port's device left: $(left | head -1)"
    fi
    if [ "${STOP:-0}" = 1 ] && [ -n "$dropped" ] && [ $((n - dropped)) -ge 20 ]; then
        log "stopping 20 s after the first drop"
        break
    fi
done
grep 'camload: .*: \(camera\|end\)' "$R/camload.log" | while read -r line; do log "$line"; done
finish "ended after $n s"
