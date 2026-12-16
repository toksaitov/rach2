#!/bin/sh
# Build and boot the standalone io_uring case for ARCH (i686 by default).
set -eu
cd "$(dirname "$0")/../../.."
ARCH=${ARCH:-i686}
case $ARCH in
    i686) build=build; musl=vendor/musl/install; flags=-m32; emulator='qemu-system-i386' ;;
    x86_64)
        build=build/x86_64
        musl=$build/vendor-work/musl/install
        flags='-m64 -Wl,-z,max-page-size=0x1000'
        emulator='qemu-system-x86_64'
        ;;
    *) echo "uring: unsupported architecture $ARCH" >&2; exit 2 ;;
esac

work=
qemu=

# Stop the emulator before removing its files.
cleanup()
{
    if [ -n "$qemu" ]; then
        kill "$qemu" 2>/dev/null || :
        wait "$qemu" || :
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
make ARCH="$ARCH" rach2 musl krffs
mkdir -p build/tmp
work=$(mktemp -d "$PWD/build/tmp/rach2-uring.XXXXXX")
# shellcheck disable=SC2086
"$ARCH-elf-gcc" $flags -O2 -Wall -Wextra -Werror -static -nostdlib \
    -isystem "$musl/include" -Wl,-z,noexecstack -o "$work/check" \
    "$musl/lib/crt1.o" "$musl/lib/crti.o" tests/system/uring/check.c \
    "$musl/lib/libc.a" -lgcc "$musl/lib/crtn.o"
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$work/check" > "$work/uring.manifest"
dd if=/dev/zero of="$work/root.krffs" bs=1048576 count=4 2>/dev/null
build/krffs/mkfs.krffs "$work/root.krffs" >/dev/null
build/krffs/stageimage.krffs "$work/uring.manifest" "$work/root.krffs"

mkfifo "$work/serial"
"$emulator" \
    -cpu max -m 256 -smp 2 -display none -serial stdio -monitor none \
    -no-reboot -nic none -kernel "$build/rach2/kernel" -initrd "$work/root.krffs" \
    -append 'console=ttyS0 panic=-1' </dev/null >"$work/serial" 2>&1 &
qemu=$!
tee "$work/console" < "$work/serial"
wait "$qemu"
qemu=
grep -q '^uring: result: pass' "$work/console"
