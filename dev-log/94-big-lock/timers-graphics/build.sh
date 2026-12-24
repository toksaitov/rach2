#!/bin/sh
# build.sh OUT SOURCE... [LINKER FLAG...]: a static x86-64 program for Rach2 and
# Linux, linked with the musl that `make ARCH=x86_64` leaves; MUSL names another.
set -e
out=$1
shift
musl=${MUSL:-$(git rev-parse --show-toplevel)/build/x86_64/vendor-work/musl/install}
gcc=x86_64-elf-gcc
exec $gcc -O2 -w -static -nostdlib -nostartfiles -nostdinc -isystem "$musl/include" \
    -isystem "$($gcc -print-file-name=include)" -Wl,-z,max-page-size=0x1000 -o "$out" \
    "$musl/lib/crt1.o" "$musl/lib/crti.o" "$@" "$musl/lib/libc.a" \
    "$($gcc -print-libgcc-file-name)" "$musl/lib/crtn.o"
