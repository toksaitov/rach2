#!/bin/bash
# hc.sh ARCH NAME...: compile and link the host tests NAME as
# tools/etude/host_prepare.c does, without running any
cd /tmp/6922/src || exit 1
A=$1; shift
O=/tmp/6922/h/$A; mkdir -p "$O"
one() {
    n=$1; f=tests/host/${n}_hosttest.c
    [ -f "$f" ] || { echo "$n: no such test"; return; }
    deps=$(grep -o 'host-deps:.*' "$f" | sed 's/host-deps://' | tr '\n' ' ' | sed "s/@ARCH@/$A/g; s/{arch}/$A/g")
    fl=$(grep -o 'host-cflags:.*' "$f" | sed 's/host-cflags://' | tr '\n' ' ' | sed "s/@ARCH@/$A/g; s/{arch}/$A/g")
    if cc -std=c99 -D_DEFAULT_SOURCE -D_FORTIFY_SOURCE=0 -fsanitize=address,undefined \
        -fno-sanitize-recover=all -g -O1 -DRACH2_HOSTTEST -Wno-empty-body -ffreestanding \
        -iquote rach2/sys -iquote rach2/sys/arch/x86 -iquote rach2/sys/arch/i686 \
        -iquote rach2/sys/lib -iquote rach2/sys/proc -I utils -I krffs -I tests/host/compat \
        $fl "$f" $deps -o "$O/$n" > "$O/$n.log" 2>&1; then
        echo "$n: links$(grep -c warning: "$O/$n.log" | sed 's/^0$//; s/^\(..*\)$/, \1 warnings/')"
    else
        echo "$n: FAILS"; grep -m6 "error\|undefined reference" "$O/$n.log" | cut -c1-220
    fi
}
export -f one; export A O
printf '%s\n' "$@" | xargs -P 8 -I{} bash -c 'one {}'
