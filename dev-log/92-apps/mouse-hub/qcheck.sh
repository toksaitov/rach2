#!/bin/sh
# qcheck.sh KERNEL: boot KERNEL, x86-64, under KVM with what build.sh built
# for the mouse-hub step, from the repository's root: a hub with a keyboard
# and a mouse behind it and uvcredir's camera on qemu-xhci, 2 GiB of memory
# and a 4 GiB ext2 disk. The guest runs the stall load whole as the LENOVO
# runs it, then camload for 20 s, and powers off. Its console is kept as
# build/tmp/6638/qcheck-NAME.log, NAME being KERNEL's file name without
# .kernel; the root, the disk and the camera's socket are removed on exit.

set -eu
[ $# -eq 1 ] || { echo 'usage: qcheck.sh KERNEL' >&2; exit 2; }
K=$1 H=dev-log/92-apps/mouse-hub T=build/tmp/6638
n=$(basename "$K" .kernel)
Q=$(mktemp -d "$T/qcheck.XXXXXX")
cam=
cleanup() { [ -z "$cam" ] || kill "$cam" 2>/dev/null || :; rm -rf "$Q"; }
trap cleanup EXIT INT TERM

dd if=/dev/zero of="$Q/root.krffs" bs=1048576 count=8 2>/dev/null
build/krffs/mkfs.krffs "$Q/root.krffs" > /dev/null
build/krffs/stageimage.krffs "$H/qcheck.manifest" "$Q/root.krffs"
dd if=/dev/zero of="$Q/data.img" bs=1048576 count=0 seek=4096 2>/dev/null
build/tools/image/mkmbr --lba "$Q/data.img" 2048:8386560:83
. tools/setup/e2fsprogs_path.sh
mke2fs -q -F -t ext2 -b 4096 -O none,filetype,sparse_super,large_file \
    -E offset=1048576 "$Q/data.img" 1048320

python3 -I tests/fixtures/uvcredir/uvcredir.py "$Q/cam.sock" > "$Q/uvcredir.log" 2>&1 &
cam=$!
i=0
while [ ! -S "$Q/cam.sock" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
timeout 900 qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 2048 \
    -kernel "$K" -initrd "$Q/root.krffs" -append console=ttyS0 \
    -drive file="$Q/data.img",format=raw,if=virtio,cache=unsafe \
    -device qemu-xhci,id=xhci -device usb-hub,bus=xhci.0,port=1 \
    -device usb-kbd,bus=xhci.0,port=1.1 -device usb-mouse,bus=xhci.0,port=1.2 \
    -chardev socket,id=cam,path="$Q/cam.sock" -device usb-redir,chardev=cam,bus=xhci.0,port=2 \
    -serial file:"$T/qcheck-$n.log" -display none -no-reboot -net none -monitor none
grep -a -e 'qcheck:' -e 'camera fixed' -e 'usb \(baseline\|start\|hold\)' -e 'end after' -e 'panic' "$T/qcheck-$n.log"
