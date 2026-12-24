#!/bin/sh
# ide.sh KERNEL NAME: reads 64 MB from an IDE disk beside the virtio root of a
# desktop-check guest under KERNEL, whose tick looks at the drive's waits; an
# ordinary kernel writes no raw disk, and press.sh writes one by swap; into
# $W/i/NAME.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
truncate -s 2G "$d/ide.img"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}" RACH2_DESKTOP_SEAT=none
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-2G}"
export RACH2_DESKTOP_DEVICES="-drive file=$d/ide.img,format=raw,if=none,id=sw ${IDE:--device ide-hd,bus=ide.0,drive=sw}"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap '[ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2" "$d/ide.img"' EXIT
trap 'exit 1' INT TERM HUP
r start || exit 1
timeout 25 sh "$T/tests/system/installed-desktop/run.sh" ssh "D=; for b in /sys/block/*; do [ \"\$(cat \$b/size)\" = 4194304 ] && D=/dev/\${b##*/}; done
echo disk: \$D; dmesg | grep -i ' ata\|ide\b\|disk1' | head
dd if=\$D of=/dev/null bs=4k count=1 2>&1 | tail -1
dd if=\$D of=/dev/null bs=1M count=64 iflag=direct 2>&1 | tail -1; echo done" < /dev/null | tr -d '\r' > "$d/all"
cat "$d/all"
tail -5 "$d/desk/serial.log" | cut -c1-200
