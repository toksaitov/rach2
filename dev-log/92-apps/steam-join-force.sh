#!/bin/sh
# steam-join-force.sh ARCH KERNEL PROGRAM LOG [WORD...]: boot KERNEL of ARCH
# (i686 or x86_64) under KVM on four processors with the static PROGRAM,
# steam-join-force.c built by vendor/musl/muslgcc, as init on a fresh ext2
# disk. The console goes to LOG and each WORD to the kernel's command line.
# MEM is the guest's memory in MiB, 1024 unless given, and LIMIT the seconds
# after which a guest that has not powered off is stopped.
set -eu
arch=$1 kernel=$2 program=$3 log=$4
shift 4
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-join.XXXXXX")
mkdir -p "$work/root/sbin"
cp "$program" "$work/root/sbin/init"
truncate -s 700M "$work/disk"
printf 'label: dos\nstart=2048, type=83\n' | sfdisk -q "$work/disk"
mke2fs -q -F -t ext2 -b 4096 -d "$work/root" -E offset=1048576,root_owner=0:0 "$work/disk" 178000
qemu=qemu-system-x86_64
[ "$arch" = x86_64 ] || qemu=qemu-system-i386
rc=0
timeout "${LIMIT:-300}" $qemu -enable-kvm -cpu host -smp 4 -m "${MEM:-1024}" -kernel "$kernel" \
    -append "console=ttyS0 rach2.root=ext2 $*" \
    -drive file="$work/disk",format=raw,if=virtio,cache=unsafe \
    -serial file:"$log" -display none -no-reboot -net none -monitor none </dev/null || rc=$?
[ "$rc" = 0 ] || echo "steam-join-force: qemu ended with $rc: $log" >&2
exit "$rc"
