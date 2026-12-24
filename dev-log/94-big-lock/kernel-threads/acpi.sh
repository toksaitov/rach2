#!/bin/sh
# acpi.sh KERNEL NAME: a desktop-check guest under KERNEL whose ACPI and PS/2
# mouse are kept at work: a card put in and taken out by PCI hot plug six times,
# whose methods and notifies kacpid runs, and 240 moves of the mouse, while a
# program resets the mouse four times by its sysfs file. Prints the interrupts,
# the events a reader of the mouse got, the holds of the big lock by kacpid and
# by vectors, and what the lock checker said; into $W/i/NAME.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
# Without its port of VMware, whose pointer takes the mouse over, QEMU has a plain one.
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY=4G RACH2_DESKTOP_DEVICES="-machine vmport=off"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
r start || exit 1
q() { python3 -I "$(dirname "$0")/qmp.py" "$d/desk/qmp" "$@"; }
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null; echo 0 > /sys/kernel/debug/bkl/calls
grep -i 'acpi\|mouse' /proc/interrupts > /tmp/before
e=\$(sed -n '/PS\/2.*Mouse/,/^\$/s/^H: .*\(event[0-9]*\).*/\1/p' /proc/bus/input/devices | head -n 1)
echo mouse at \$e; for p in /sys/bus/serio/devices/*; do echo \${p##*/} \$(cat \$p/description \$p/protocol 2> /dev/null); done
setsid sh -c \"timeout 8 cat /dev/input/\$e | wc -c > /tmp/events\" > /dev/null 2>&1 &
setsid sh -c 'for i in 1 2 3 4; do sleep 2; echo 80 > /sys/bus/serio/devices/serio1/rate && echo rate set; done' > /tmp/rate 2>&1 &" < /dev/null | tr -d '\r' > "$d/start"
set --
for i in 1 2 3 4 5 6; do
    set -- "$@" "netdev_add type=user,id=n$i" "device_add driver=virtio-net-pci,id=c$i,netdev=n$i"
    for j in 1 2; do
        for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
            set -- "$@" "human-monitor-command command-line=mouse_move $m 3" sleep=.02
        done
        [ $j = 1 ] && set -- "$@" "device_del id=c$i"
    done
    set -- "$@" "netdev_del id=n$i"
done
q "$@"
r ssh "sleep 6; cat /tmp/before; grep -i 'acpi\|mouse' /proc/interrupts; cat /tmp/rate
echo \$((\$(cat /tmp/events) / 24)) events of the mouse
grep 'kacpid\|psmoused\|^vector' /sys/kernel/debug/bkl/calls
dmesg | grep -c 'hotplug: added'; dmesg | grep -c 'hotplug: ejected'
dmesg | grep -i 'lockdep\|inversion\|panic\|acpica: ACPI Err\|mouse' | tail
if [ -r /proc/lockdep ]; then echo ==lockdep; cat /proc/lockdep; fi" < /dev/null | tr -d '\r' > "$d/end"
sed '/^==lockdep/,$d' "$d/end" | cat "$d/start" - > "$d/all"
cat "$d/all"
