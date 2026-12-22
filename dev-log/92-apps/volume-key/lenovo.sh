#!/bin/sh
# lenovo.sh: press the volume key in a session of its own on an installed
# machine, silently, and read what labwc's fork holds and what the sound loses.
#
# Usage: lenovo.sh OUT PRESSES < TAR
#
# Run as root on the machine, with TAR on standard input, which holds the
# programs tone, lat and wtype, and session.sh. Nothing is installed: the files
# lie in /run/volume-key, and the session is a transient unit whose account
# systemd makes for it and takes away (DynamicUser), with a home, a PipeWire
# and a labwc of its own that no screen shows. The programs find their
# libraries in the system's store. OUT, a directory to make under /run or
# /tmp, gets each pass's files, and the caller removes it.
#
# It starts only while the card is silent (`vol` and `speaker` at 0), nobody
# with an account of the machine's is signed in and nothing plays, changes no
# level of the card, and stops at once when somebody signs in or uses the
# machine's keyboard. The status is 0 after all passes, 3 when it stopped for
# somebody and 1 when it could not run.
set -u
PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH mixer=/data/nixos/mixer
out=$1 presses=$2
dir=/run/volume-key unit=volume-key

fail() { echo "lenovo: $*" >&2; exit 1; }
people() { loginctl list-sessions --no-legend | awk '$2 >= 1000 && $2 < 60000' | wc -l; }
keys() { awk '/ (kbd|mouse)$/ {for (i = 2; i <= NF && $i ~ /^[0-9]+$/; i++) n += $i} END {print n + 0}' /proc/interrupts; }
lat=
cleanup() { [ -z "$lat" ] || kill "$lat" 2> /dev/null; systemctl stop $unit 2> /dev/null; systemctl reset-failed $unit 2> /dev/null; rm -rf $dir; }

[ "$(id -u)" = 0 ] || fail "run as root"
[ "$(people)" = 0 ] || fail "somebody is signed in"
$mixer | awk '$1 == "vol" {vol = $2} $1 == "speaker" && $2 != "0:0" {loud = 1}
    END {exit !(vol == "0:0" && !loud)}' || fail "the card is not silent: $($mixer | tr '\n' ' ')"
[ ! -e $dir ] || fail "$dir is there"
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -m 0755 $dir "$out" && tar -C $dir -xf - || fail "the files could not be laid out"
chown -R 0:0 $dir && chmod 0755 $dir/*
$mixer > "$out/mixer.0"
cat /proc/audio > "$out/audio.0"
before=$(keys)

systemd-run -q --unit=$unit -p DynamicUser=yes -p User=volume-key -p RuntimeDirectory=volume-key-home \
    -p RuntimeDirectoryMode=0700 -p SupplementaryGroups="audio video render" \
    -p RuntimeMaxSec=$((presses * 5 + 90)) -p StandardOutput="file:$out/session.log" -p StandardError="inherit" \
    /run/current-system/sw/bin/bash $dir/session.sh "$presses" || fail "the session did not start"

# The real-time thread's wakes and the kernel's long holds, in the last pass.
watched=
while systemctl is-active -q $unit; do
    if [ "$(people)" != 0 ] || [ "$(keys)" != "$before" ]; then
        systemctl stop $unit
        echo "lenovo: stopped: somebody is at the machine" >&2
        exit 3
    fi
    if [ -z "$watched" ] && grep -q '^pass watched' "$out/session.log"; then
        watched=1
        cut -d' ' -f1 /proc/uptime > "$out/watched.at"
        cat /sys/kernel/debug/bkl/calls > "$out/calls.0"
        $dir/lat "$presses" 500 > "$out/lat" 2>&1 &
        lat=$!
    fi
    sleep 1
done
wait
cat /sys/kernel/debug/bkl/calls > "$out/calls.1"
cat /sys/kernel/debug/bkl/long > "$out/long"
cat /proc/audio > "$out/audio.1"
$mixer > "$out/mixer.1"
cmp -s "$out/mixer.0" "$out/mixer.1" || echo "lenovo: the card's levels changed" >&2
grep -q '^end' "$out/session.log" || fail "the session ended early: $(tail -n 3 "$out/session.log")"
