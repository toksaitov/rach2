#!/bin/bash
# progs.sh NAME...: init and the programs tests/musl/NAME.c or /tmp/6922/g/NAME.c
# for both architectures, in /tmp/6922/p/ARCH/
cd /tmp/6922 || exit 1
for a in x86_64 i686; do
    mkdir -p p/$a
    for n in init sh "$@"; do
        s=g/$n.c; [ -f $s ] || s=src/tests/musl/$n.c
        d=$(sed -n 's/^.*link-deps: *//p' $s | tr ' ' '\n' | sed '/^$/d;s,^,src/,' | tr '\n' ' ')
        bash g/prog.sh $a p/$a/$n $s $d || echo "progs: $a $n failed"
    done
done
ls -la p/x86_64 | tail -n +4 | awk '{print $5, $9}' | tr '\n' ' '
