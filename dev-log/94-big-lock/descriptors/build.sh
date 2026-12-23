#!/bin/sh
# build.sh OUT SOURCE... [LINKER FLAG...]: a static program for Rach2 and Linux,
# linked with the musl that `make ARCH=$ARCH musl` leaves, ARCH being x86_64 or
# i686, x86_64 by default; MUSL names another.
set -e
out=$1
shift
arch=${ARCH:-x86_64}
top=$(git rev-parse --show-toplevel)
case $arch in
i686) musl=${MUSL:-$top/vendor/musl/install} ;;
*) musl=${MUSL:-$top/build/$arch/vendor-work/musl/install} ;;
esac
gcc=$arch-elf-gcc
exec $gcc -O2 -w -static -nostdlib -nostartfiles -nostdinc -isystem "$musl/include" \
    -isystem "$($gcc -print-file-name=include)" -Wl,-z,max-page-size=0x1000 -o "$out" \
    "$musl/lib/crt1.o" "$musl/lib/crti.o" "$@" "$musl/lib/libc.a" \
    "$($gcc -print-libgcc-file-name)" "$musl/lib/crtn.o"
