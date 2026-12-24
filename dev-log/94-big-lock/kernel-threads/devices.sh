#!/bin/sh
# devices.sh KERNEL NAME: a desktop-check guest under KERNEL in which each kind
# of device comes, changes and goes: a loop device by hand and by a mount, the
# partitions of a disk, a disk, a stick and a card of the network put in and
# taken out, a disk's size, interfaces made, renamed, moved to a namespace and
# lost with it, and a simulated radio with its switch. Prints the uevents by
# kind and what unkicked.py's kernel logged; into $W/i/NAME.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY=4G
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2" "$d"/*.img' EXIT
trap 'exit 1' INT TERM HUP
for f in one two; do
    truncate -s 64M "$d/$f.img"
    echo 2048,16384 | sfdisk -q "$d/$f.img"
    mkfs.ext2 -q -E offset=1048576 "$d/$f.img" 8M
done
r start || exit 1
q() { python3 -I "$(dirname "$0")/qmp.py" "$d/desk/qmp" "$@"; }
r ssh "udevadm monitor --kernel > /tmp/events 2>&1 &
sleep 1
echo links > /dev/kmsg
ip link add v0 type veth peer name v1; sleep .3; ip link set v0 down; ip link set v0 name w0; sleep .3
ip link add b0 type bridge; sleep .3; ip link del b0; sleep .3
ip tuntap add t0 mode tap; sleep .3; ip tuntap del t0 mode tap; sleep .3
ip netns add n; ip link set v1 netns n; sleep .3; ip -n n link set v1 name x1; sleep .3
ip netns del n; sleep .3; ip link del w0 2> /dev/null; sleep .3
echo radio > /dev/kmsg
( exec 9<> /dev/wsim; sleep .5 ); sleep .5" < /dev/null
r ssh "echo hotplug > /dev/kmsg" < /dev/null
q "blockdev-add driver=raw,node-name=one,file.driver=file,file.filename=$d/one.img" \
  "device_add driver=virtio-blk-pci,id=vb,drive=one" sleep=1.5
r ssh "echo loop > /dev/kmsg; mkdir -p /tmp/d /tmp/m; mount /dev/disk1p1 /tmp/d
truncate -s 4M /tmp/d/a; mkfs.ext2 -q /tmp/d/a
l=\$(losetup -f --show /tmp/d/a); sleep .3; losetup -d \$l; sleep .3
mount -o loop /tmp/d/a /tmp/m; sleep .3; umount /tmp/m; sleep .3; umount /tmp/d" < /dev/null
# The host writes another table, as a program in the guest may not.
printf '2048,16384\n20480,16384\n' | sfdisk -q --no-reread "$d/one.img"
r ssh "echo table > /dev/kmsg; blockdev --rereadpt /dev/disk1" < /dev/null
dd if=/dev/zero of="$d/one.img" bs=512 count=1 conv=notrunc 2> /dev/null
r ssh "blockdev --rereadpt /dev/disk1" < /dev/null
q "block_resize node-name=one,size=#134217728" sleep=1 "device_del id=vb" sleep=1.5 \
  "blockdev-add driver=raw,node-name=two,file.driver=file,file.filename=$d/two.img" \
  "device_add driver=usb-storage,id=us,bus=xhci.0,drive=two" sleep=3 "device_del id=us" sleep=1.5 \
  "netdev_add type=user,id=n2" "device_add driver=virtio-net-pci,id=vn,netdev=n2" sleep=1.5 \
  "device_del id=vn" sleep=1.5
r ssh "pkill udevadm; grep -o '\] .* (.*' /tmp/events | tr -s ' ' | sort | uniq -c
dmesg | grep 'kueventd: \(UNKICKED\|late\|the test\)'" < /dev/null | tr -d '\r' > "$d/all"
cat "$d/all"
