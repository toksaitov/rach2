#!/bin/bash
# prog.sh ARCH OUT SOURCE...: a static program for a guest
P=/home/testing/rach2/build/worktrees/prepare
a=$1 o=$2; shift 2
if [ $a = x86_64 ]; then M=$P/build/x86_64/vendor-work/musl/install; F=-m64; else M=$P/vendor/musl/install; F=-m32; fi
$a-elf-gcc $F -O2 -w -static -nostdlib -nostartfiles -nostdinc -isystem $M/include -isystem $($a-elf-gcc -print-file-name=include) \
    -I/tmp/6922/src/utils -I/tmp/6922/src/tests -I/tmp/6922/src/tests/musl \
    -Wl,-z,max-page-size=0x1000 -Wl,-z,noexecstack -o $o $M/lib/crt1.o $M/lib/crti.o "$@" $M/lib/libc.a $($a-elf-gcc -print-libgcc-file-name) $M/lib/crtn.o
