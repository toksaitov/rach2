#!/bin/sh
# guest.sh PROG ARG TAG [KIND...]: PROG.c of this folder with the argument ARG,
# in a guest on each of TAG's kernels of build.sh, all at once: 64, 32 and dep,
# or the KINDs. What the serial port prints is left in $W/r/PROG-ARG-TAG-KIND,
# ARG without its colons, and the rows of it are printed. typist.py types at the
# port and at QEMU's monitor what the program asks for. TREE is a built tree, for
# its musl and its KRFFS tools.
# EXTRA adds words to QEMU's line: -smp 2 for con's h; for its n, on one kernel
# at a time, netconsole's:
#   -nic user,model=virtio-net-pci -name NCPORT5200
#   -append netconsole=6665@10.0.2.15/eth0,5200@10.0.2.2/52:55:0a:00:02:02
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/terminals-input}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
prog=$1 arg=$2 tag=$3
name=$prog-$(echo "$arg" | tr -d :)-$tag
shift 3
[ $# -gt 0 ] || set -- 64 32 dep
case $prog:$arg in
inp:*v*) D="-device qemu-xhci,id=xhci -device usb-kbd,id=kb,bus=xhci.0 -device usb-mouse,id=ms,bus=xhci.0" ;;
inp:* | count:*) D="-device virtio-keyboard-pci -device virtio-mouse-pci" ;;
*) D= ;;
esac
mkdir -p "$W/r"

# compile NAME BITS: the static program $W/r/NAME-BITS
compile() {
    case $2 in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    # shellcheck disable=SC2046
    $cc -m"$2" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$W/r/$1-$2.$$" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$S/$1.c" "$m/lib/libc.a" $($cc -m"$2" -print-libgcc-file-name) "$m/lib/crtn.o" &&
        mv "$W/r/$1-$2.$$" "$W/r/$1-$2"
}

# run KIND: one guest
run() {
    bits=64 o=$W/r/$name-$1
    [ "$1" != 32 ] || bits=32
    printf '%s\n' "$arg" > "$o.arg"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\nfile 0755 /sbin/prog %s\nfile 0644 /sbin/arg %s\n' \
        "$W/r/init-$bits" "$W/r/$prog-$bits" "$o.arg" > "$o.list"
    rm -f "$o.root" "$o.mon" && truncate -s 4M "$o.root" &&
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null || return 1
    # shellcheck disable=SC2086
    python3 -I "$S/typist.py" "$o" timeout "${LIMIT:-40}" qemu-system-x86_64 -nodefaults \
        -machine pc,vmport=off -accel kvm -cpu host -smp 4 -m 512 -kernel "$W/k/$tag$1" -initrd "$o.root" \
        $D $EXTRA -monitor "unix:$o.mon,server,nowait" -serial stdio -display none -no-reboot
    echo "guest: qemu ended $?" >> "$o"
    rm -f "$o.root" "$o.list" "$o.arg" "$o.mon"
}

for b in 64 32; do compile init $b && compile "$prog" $b || exit 1; done
for k in "$@"; do run "$k" & done
wait
for k in "$@"; do
    echo "== $k"
    tr -d '\r' < "$W/r/$name-$k" |
        grep -aE 'expected|right:|WRONG|turns|took|^(PTS|CON|INP) |^(HOLDS|COUNT) |lockdep:|panic: (stopped|report)|init: status'
done
