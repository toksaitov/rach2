#!/bin/bash
# hostone.sh TREE NAME: compile one host test from the lists in its header
cd /tmp/6921/$1 || exit 1
f=tests/host/$2_hosttest.c
deps=$(sed -n 's/^ \* host-deps: //p' $f | tr '\n' ' ')
flags=$(sed -n 's/^ \* host-cflags: //p' $f | tr '\n' ' ')
mkdir -p build/tmp
cc -std=c99 -D_DEFAULT_SOURCE -D_FORTIFY_SOURCE=0 -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 -DRACH2_HOSTTEST -Wno-empty-body -ffreestanding \
    -iquote rach2/sys -iquote rach2/sys/arch/x86 -iquote rach2/sys/arch/i686 -iquote rach2/sys/lib -iquote rach2/sys/proc -I utils -I krffs -I tests/host/compat \
    $flags -o build/tmp/$2 $f $deps > build/tmp/$2.build 2>&1
echo "$2: compile status $?"; grep -m12 "error\|undefined" build/tmp/$2.build | cut -c1-220
