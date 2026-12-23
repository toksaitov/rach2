#!/bin/sh
# build.sh OUT SOURCE...: a static program for Rach2 with the tree's musl. MUSL names another
# musl, CROSS another compiler (i686-elf). The kernel's headers are the host's.
set -e
out=$1
shift
musl=${MUSL:-$(git rev-parse --show-toplevel)/build/x86_64/vendor-work/musl/install}
gcc=${CROSS:-x86_64-elf}-gcc
exec "$gcc" -O2 -w -static -nostdlib -nostartfiles -nostdinc -isystem "$musl/include" \
    -isystem "$("$gcc" -print-file-name=include)" -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu \
    -Wl,-z,max-page-size=0x1000 -o "$out" "$musl/lib/crt1.o" "$musl/lib/crti.o" "$@" "$musl/lib/libc.a" \
    "$("$gcc" -print-libgcc-file-name)" "$musl/lib/crtn.o"
