#!/bin/sh
# build.sh OUT SOURCE [i686]: a static program for a guest, linked with the musl
# that `make` leaves; run in a tree that has built the kernel's programs for that
# architecture. HEADERS names a folder with Linux's headers, /usr/include unless
# set.
set -e
top=$(git rev-parse --show-toplevel) out=$1 src=$2 h=${HEADERS:-/usr/include}
case $3 in
i686) gcc=i686-elf-gcc musl=$top/vendor/musl/install ;;
*) gcc=x86_64-elf-gcc musl=$top/build/x86_64/vendor-work/musl/install ;;
esac
exec $gcc -O2 -w -static -nostdlib -nostartfiles -nostdinc -D__linux__ -isystem "${MUSL:-$musl}/include" \
    -isystem "$($gcc -print-file-name=include)" -idirafter "$h" -Wl,-z,max-page-size=0x1000 -o "$out" \
    "${MUSL:-$musl}/lib/crt1.o" "${MUSL:-$musl}/lib/crti.o" "$src" "${MUSL:-$musl}/lib/libc.a" \
    "$($gcc -print-libgcc-file-name)" "${MUSL:-$musl}/lib/crtn.o"
