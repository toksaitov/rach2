#!/bin/sh
#
# run.sh: boot the virtiofs case from the top of the tree: process 1 is
# check.c, which mounts a read-only share of a small tree through virtiofsd
# and checks what the guest can and cannot do with it. When it prints
# VIRTIOFS STOP, this script stops virtiofsd and answers on the guest's
# console, and the guest checks what is left. The guest powers off after its
# result, VIRTIOFS OK or VIRTIOFS FAIL. ARCH is i686, the default, or x86_64.

set -eu
work=
trap 'if [ -n "$work" ]; then sh tools/etude/virtiofs/share.sh stop "$work/share"; rm -rf "$work"; fi' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

ARCH=${ARCH:-i686}
case "$ARCH" in
    i686) build=build; qemu="qemu-system-i386" ;;
    x86_64) build=build/x86_64; qemu="qemu-system-x86_64" ;;
    *) echo "virtiofs: unknown architecture $ARCH" >&2; exit 2 ;;
esac

TMPDIR=$PWD/build/tmp
mkdir -p "$TMPDIR"
export TMPDIR

libc=$(make -s ARCH="$ARCH" print-native-libc-inputs)
prefix=$(printf '%s\n' "$libc" | sed -n '1p')
stamp=$(printf '%s\n' "$libc" | sed -n '3p')
make -s ARCH="$ARCH" rach2 krffs "$stamp"
work=$(mktemp -d "$TMPDIR/rach2-virtiofs.XXXXXX")

"${ARCH}-elf-gcc" -O2 -Wall -Wextra -Werror -static -nostdlib -nostartfiles \
    -isystem "$prefix/include" -Wl,-z,noexecstack -Wl,-z,max-page-size=0x1000 \
    "$prefix/lib/crt1.o" "$prefix/lib/crti.o" tests/system/virtiofs/check.c \
    "$prefix/lib/libc.a" -lgcc "$prefix/lib/crtn.o" -o "$work/init"

# The shared tree: a small file, a link to it, a file of many pages whose
# bytes check.c computes, a directory of many names, a file nothing reads
# before the daemon goes, and a program.
tree=$work/tree
mkdir -p "$tree/many"
printf 'virtiofs\n' > "$tree/small"
chmod 0644 "$tree/small"
ln -s small "$tree/link"
printf 'late\n' > "$tree/late"
python3 -I -c '
import sys
n = 3 * 1024 * 1024 + 1000
sys.stdout.buffer.write(bytes((i * 7 + i // 4096) & 0xff for i in range(n)))
' > "$tree/big"
i=0
while [ "$i" -lt 300 ]; do
    printf '%d\n' "$i" > "$tree/many/n$i"
    i=$((i + 1))
done
cp "$work/init" "$tree/hello"
chmod 0755 "$tree/hello"

printf 'file 0755 /sbin/init %s/init\n' "$work" > "$work/image.manifest"
dd if=/dev/zero of="$work/root.krffs" bs=1048576 count=4 2>/dev/null
build/krffs/mkfs.krffs "$work/root.krffs" >/dev/null
build/krffs/stageimage.krffs "$work/image.manifest" "$work/root.krffs"

sh tools/etude/virtiofs/share.sh start "$work/share" "$tree"
mkfifo "$work/in" "$work/out"
# shellcheck disable=SC2046
"${RACH2_QEMU:-$qemu}" -cpu max -m 256 -smp 2 -display none -serial stdio -monitor none \
    -no-reboot -nic none -kernel "$build/rach2/kernel" -initrd "$work/root.krffs" \
    -append 'console=ttyS0 panic=-1' \
    -object memory-backend-memfd,id=mem,size=256M,share=on -machine memory-backend=mem \
    $(sh tools/etude/virtiofs/share.sh qemu "$work/share" share) \
    < "$work/in" > "$work/out" 2>&1 &
qemu_pid=$!
exec 3> "$work/in"
while IFS= read -r line; do
    printf '%s\n' "$line"
    printf '%s\n' "$line" >> "$work/console"
    case $line in
        *"VIRTIOFS STOP"*)
            daemon=$(cat "$work/share/pid")
            kill "$daemon"
            while kill -0 "$daemon" 2> /dev/null; do
                sleep 0.1
            done
            printf 'k\n' >&3
            ;;
    esac
done < "$work/out"
exec 3>&-
wait "$qemu_pid"
grep -q '^VIRTIOFS OK' "$work/console"
