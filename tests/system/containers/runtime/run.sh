#!/bin/sh
# Boot the check of runc's containers from the top of the tree.

set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

ARCH=${ARCH:-i686}
case "$ARCH" in
    i686) build=build; qemu="qemu-system-i386" ;;
    x86_64) build=build/x86_64; qemu="qemu-system-x86_64" ;;
    *) echo "runtime: unknown architecture $ARCH" >&2; exit 2 ;;
esac

TMPDIR=$PWD/build/tmp
mkdir -p "$TMPDIR"
export TMPDIR

libc=$(make -s ARCH="$ARCH" print-native-libc-inputs)
prefix=$(printf '%s\n' "$libc" | sed -n '1p')
stamp=$(printf '%s\n' "$libc" | sed -n '3p')
make -s ARCH="$ARCH" "$stamp"
make -s ARCH="$ARCH" rach2 krffs runc
work=$(mktemp -d "$TMPDIR/rach2-runtime.XXXXXX")

for program in check probe; do
    "${ARCH}-elf-gcc" -O2 -Wall -Wextra -Werror -static -nostdlib -nostartfiles \
        -isystem "$prefix/include" -Wl,-z,noexecstack -Wl,-z,max-page-size=0x1000 \
        "$prefix/lib/crt1.o" "$prefix/lib/crti.o" "tests/system/containers/runtime/$program.c" \
        "$prefix/lib/libc.a" -lgcc "$prefix/lib/crtn.o" -o "$work/$program"
done
# The host's root holds runc and the container's root, /ctr, the probe and
# the mount points the configuration names.
cat > "$work/image.manifest" <<MANIFEST
file 0755 /sbin/init $work/check
dir 0755 /usr
dir 0755 /usr/bin
file 0755 /usr/bin/runc $build/vendor/runc/runc
dir 0755 /run
dir 0755 /ctr
file 0755 /ctr/probe $work/probe
dir 0755 /ctr/proc
dir 0755 /ctr/dev
dir 0755 /ctr/sys
MANIFEST
dd if=/dev/zero of="$work/root.krffs" bs=1048576 count=16 2>/dev/null
build/krffs/mkfs.krffs "$work/root.krffs" >/dev/null
build/krffs/stageimage.krffs "$work/image.manifest" "$work/root.krffs"
{
    "${RACH2_QEMU:-$qemu}" -accel kvm -accel tcg -cpu max -m 512 -smp 2 -display none -serial stdio -monitor none \
        -no-reboot -nic none -kernel "$build/rach2/kernel" -initrd "$work/root.krffs" \
        -append 'console=ttyS0 panic=-1' </dev/null && : > "$work/powered-off"
} | tee "$work/console"
test -f "$work/powered-off"
grep -q '^RUNTIME OK' "$work/console"
