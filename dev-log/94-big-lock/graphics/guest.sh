#!/bin/sh
# guest.sh KERNEL PROGRAM OUT [BOOT-LINE [QEMU-ARGUMENT...]]: PROGRAM as process 1
# on KERNEL with four processors, its console in OUT. The guest ends by itself, or
# after LIMIT seconds. Its scratch is in TMPDIR and goes at the end.
#
#   core.c       "rach2.vkms", or -device bochs-display with "only=vram"
#   virtio.c     -device virtio-vga-gl -display egl-headless
#   camera.c     "rach2.vtest=1"; the USB camera through camera.sh
#   chroot-exit.c nothing
#   replug.c     "rach2.vtest=1" -device virtio-gpu-pci -device virtio-gpu-pci
#   errstate.c   "rach2.i915fake" -device edu
#   opens.c      "rach2.vkms rach2.vtest=1"
#
# "only=ROW,..." runs those rows alone. On a kernel of the lock checker built with
# off.patch, "norace=NAME" switches off the locks whose names begin with NAME.
k=$1 p=$2 out=$3 line=$4
[ $# -ge 4 ] && shift 4 || shift 3
krffs=${KRFFS:-$(git rev-parse --show-toplevel)/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/guest.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$p" >"$t/list"
truncate -s 8M "$t/root" && "$krffs/mkfs.krffs" "$t/root" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/root" >/dev/null || exit 1
case " $* " in *" -display "* | *" -vnc "*) ;; *) set -- -display none "$@" ;; esac
timeout "${LIMIT:-60}" qemu-system-x86_64 -nodefaults -enable-kvm -cpu host -smp 4 -m "${MEM:-768}" \
    -kernel "$k" -initrd "$t/root" -serial "file:$out" -no-reboot \
    -append "console=ttyS0 $line" "$@" </dev/null
