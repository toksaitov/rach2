#!/bin/sh
# rach2.sh KERNEL PROGRAM OUT LIMIT: PROGRAM, later.c or sleepy.c built by
# ../timers-graphics/build.sh, as process 1 of a guest with a virtio disk of one
# queue, started by guest_limit.py. OUT gets the console, and OUT.stopped the
# reading of a guest that LIMIT seconds did not end.
#
# RING=1 leaves QEMU its io_uring. TRACE=FILE preloads main-loop.c, and FDS=N
# holds its window open, as in bare.sh.
top=$(git rev-parse --show-toplevel)
here=$(cd "$(dirname "$0")" && pwd)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/rach2.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/root" && "$krffs/mkfs.krffs" "$t/root" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/root" >/dev/null &&
    truncate -s 64M "$t/disk" && mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -F "$t/disk" || exit 1
[ -z "$TRACE" ] || cc -shared -fPIC -O2 -w -o "$t/main-loop.so" "$here/main-loop.c" || exit 1
python3 -I -c 'import sys
sys.path.insert(0, sys.argv.pop(1))
import guest_limit
if sys.argv.pop(1):
    guest_limit.refuse_uring = lambda: None
sys.exit(guest_limit.main(sys.argv[1:]))' "$top/tests/system" "$RING" "$4" "$3.stopped" \
    env ${TRACE:+"LD_PRELOAD=$t/main-loop.so"} qemu-system-x86_64 -nodefaults -enable-kvm -cpu host \
    -smp 4 -m 512 -kernel "$1" -initrd "$t/root" -append console=ttyS0 -serial "file:$3" -display none \
    -no-reboot -drive "file=$t/disk,format=raw,if=none,id=d,cache=unsafe" \
    -device virtio-blk-pci,drive=d,num-queues=1
status=$?
echo "rach2.sh: status $status: $(tr -d '\r' <"$3" | grep -a 'sleepy: \|held: \|panic' | sed 's/^.*\] //' | tr '\n' ' ')"
exit $status
