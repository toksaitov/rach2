#!/bin/sh
#
# linux.sh BZIMAGE OUTDIR: run tcplatemusl's eight variants at once on eight
# Linux guests under KVM, as `tests/run tcploop` ran them on Rach2, each with
# four connections and the clocks, its output in OUTDIR/VARIANT.log. Run from
# the top of the tree, which it builds the guests' static programs in.
#
set -eu
kernel=$1
out=$2
mkdir -p "$out/root/dev" "$out/root/proc"
cc -O2 -static -o "$out/root/init" dev-log/92-apps/loopback/lginit.c
cc -O2 -static -o "$out/root/tcplate" tests/musl/tcplatemusl.c
(cd "$out/root" && find . | cpio -o -H newc --quiet) > "$out/init.cpio"

# one NAME ARGS...: one guest of 4 processors and 512 MiB, as the case's.
one()
{
    name=$1
    shift
    qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu max -smp 4 -m 512M \
        -no-reboot -kernel "$kernel" -initrd "$out/init.cpio" -serial file:"$out/$name.log" \
        -append "console=ttyS0 quiet loglevel=1 rdinit=/init -- -c 4 -g 50 $*" < /dev/null
}

one desktop &
one large -b 56:64 &
one nagle -n 0 &
one noacks -A 0 &
one probing -m 1 &
one quiet -p 0 &
one slowreader -d 40 &
one small -b 1:8 &
wait
