#!/bin/sh
# use.sh KERNEL NAME: an installed desktop on KERNEL, of last-reads/sites.py: the
# places that take the big lock up to the login, into $W/use-NAME/login, and
# while the devices of this card are used, into use, for holds.py; what each use
# answered, the units that failed and a picture. DISK is run.sh's disk.
W=${W:-/tmp/small-devices}
T=${TREE:-$(git -C "$(dirname "$0")" rev-parse --show-toplevel)}
d=$W/use-$2
rm -rf "$d"; mkdir -p "$d"
export RACH2_DESKTOP="$d/m" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop.disk}" RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY=4G
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; rm -f "$d/m/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
B=/sys/kernel/debug/bkl
r start > "$d/start" 2>&1 || { tail -n 5 "$d/start"; exit 1; }
r login >> "$d/start" 2>&1 || { tail -n 5 "$d/start"; exit 1; }
sleep 3
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null; cat $B/tick; echo 0 > $B/tick" < /dev/null | tr -d '\r' > "$d/login"
r ssh 'u() { runuser -u test -- env XDG_RUNTIME_DIR=/run/user/$(id -u test) "$@"; }
play() { head -c "$1" /dev/urandom | u paplay --raw --rate=44100 --channels=2 --volume=3000; echo "play $?"; }
for i in 1 2 3; do play 176400; done
play 352800 &
for v in 30 40 50 60 35; do u pactl set-sink-volume @DEFAULT_SINK@ $v%; done
wait
u pactl get-sink-volume @DEFAULT_SINK@ | head -1
rfkill block all; rfkill unblock all; rfkill list
for i in 1 2 3; do hwclock -r; done
upower -d | grep -c Device
truncate -s 4M /tmp/l.img; L=$(losetup -f --show /tmp/l.img); losetup -d "$L"; echo "loop $L $?"' < /dev/null 2>&1 | tr -d '\r' > "$d/answers"
r ssh "cat $B/tick" < /dev/null | tr -d '\r' > "$d/use"
r ssh 'systemctl is-system-running; systemctl --failed --no-legend; cat /proc/lockdep_stats 2> /dev/null' < /dev/null | tr -d '\r' > "$d/state"
r shot "$d/screen.png"
cat "$d/answers" "$d/state"
