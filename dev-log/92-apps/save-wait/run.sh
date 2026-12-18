#!/bin/sh
#
# run.sh: time the saves of beside.c on each kernel given, in QEMU under
# KVM on the testing host, as the demo's measurement of 17 December did.
#
# Usage: run.sh OUT KERNEL...
#
# Builds beside.c for x86-64 with the tree's musl and a RAM root that holds
# it as /sbin/init, then for each KERNEL makes a volume of 24 GiB with the
# features of the LENOVO's data partition, sparse, under build/tmp, boots
# KERNEL with 6 GiB, 4 processors and that volume as a virtio disk, and
# writes the console to OUT.N, N counting the kernels from 1, with the last
# line of e2fsck -fn on the volume after the guest has powered off. Each
# guest copies 4 GiB twice and saves 10 times beside each copy. The volume goes
# after each boot, and the rest of the scratch at the end. A guest that has
# not powered off after 30 minutes is stopped. Run from the repository root,
# after `make ARCH=x86_64 rach2` has built the musl and the KRFFS tools.

set -u

out=${1:?usage: run.sh OUT KERNEL...}
shift
[ $# -gt 0 ] || { echo "usage: run.sh OUT KERNEL..." >&2; exit 2; }
here=$(dirname "$0")
musl=build/x86_64/vendor-work/musl/install
data=sparse_super,large_file,filetype,dir_index,resize_inode,ext_attr,^has_journal,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p build/tmp
work=$(mktemp -d "$PWD/build/tmp/rach2-beside.XXXXXX") || exit 1
x86_64-elf-gcc -m64 -Wl,-z,max-page-size=0x1000 -O2 -Wall -Wextra -Werror -static -nostdlib \
    -isystem "$musl/include" -Wl,-z,noexecstack -o "$work/init" "$musl/lib/crt1.o" \
    "$musl/lib/crti.o" "$here/beside.c" "$musl/lib/libc.a" -lgcc "$musl/lib/crtn.o" || exit 1
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$work/init" > "$work/manifest"
# A scratch root, so the KRFFS tools alone, without mkimage.sh's set-id guard
# for the images the build ships.
dd if=/dev/zero of="$work/root.krffs" bs=1048576 count=4 2> /dev/null &&
    build/krffs/mkfs.krffs "$work/root.krffs" > /dev/null &&
    build/krffs/stageimage.krffs "$work/manifest" "$work/root.krffs" > /dev/null || exit 1

n=0
for kernel in "$@"; do
    n=$((n + 1))
    truncate -s 24G "$work/disk.img" &&
        /usr/sbin/mke2fs -q -F -t ext2 -T huge -b 4096 -I 256 -O "$data" "$work/disk.img" || exit 1
    echo "run.sh: kernel $kernel" > "$out.$n"
    timeout 1800 qemu-system-x86_64 -accel kvm -cpu max -m 6144 -smp 4 -nodefaults \
        -display none -no-reboot -serial stdio -monitor none -kernel "$kernel" \
        -initrd "$work/root.krffs" -append "console=ttyS0 panic=-1 beside.mib=4096 beside.saves=10" \
        -drive "file=$work/disk.img,format=raw,if=virtio" < /dev/null >> "$out.$n" 2>&1
    echo "run.sh: qemu exits $?" >> "$out.$n"
    LC_ALL=C /usr/sbin/e2fsck -fn "$work/disk.img" 2>&1 | tail -n 1 | sed 's/^/run.sh: e2fsck: /' >> "$out.$n"
    rm -f "$work/disk.img"
done
