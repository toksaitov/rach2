#!/bin/sh
# build.sh TREE [OUT]: the roots of the guests of set.sh and wset.sh, in OUT/r,
# with kill.c and wset.c as their init on both architectures, and beside them
# the scripts and tests/system/guest_limit.py, so that OUT is a directory to run
# them in: OUT/disks.sh once, then OUT/set.sh. TREE is a built tree, for its
# musl and its KRFFS tools. A commit's kernels go into OUT/k as TAG64 and TAG32.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
T=$(cd "$1" && pwd)
W=${2:-$top/build/tmp/memory-used-up}
mkdir -p "$W/r" "$W/k"
cp "$S"/*.sh "$top/tests/system/guest_limit.py" "$W/"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    for prog in kill wset; do
        o=$W/r/$prog-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -I "$top" -isystem "$m/include" \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$prog.c" \
            "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
done
