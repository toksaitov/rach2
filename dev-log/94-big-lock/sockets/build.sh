#!/bin/sh
# build.sh OUT SOURCE... [LINKER FLAG...]: a static program for Rach2 and Linux,
# x86-64 or with ARCH=i686 32-bit, linked with the musl in MUSL, by default the
# one `make ARCH=x86_64 musl` leaves.
set -e
out=$1
shift
musl=${MUSL:-$(git rev-parse --show-toplevel)/build/x86_64/vendor-work/musl/install}
gcc=${ARCH:-x86_64}-elf-gcc
exec $gcc -O2 -w -static -nostdlib -nostartfiles -nostdinc -isystem "$musl/include" \
    -isystem "$($gcc -print-file-name=include)" -Wl,-z,max-page-size=0x1000 -o "$out" \
    "$musl/lib/crt1.o" "$musl/lib/crti.o" "$@" "$musl/lib/libc.a" \
    "$($gcc -print-libgcc-file-name)" "$musl/lib/crtn.o"
