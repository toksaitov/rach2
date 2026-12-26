#!/bin/sh
# build.sh TREE OUT: the roots OUT/r/call-64.root and call-32.root with call.c
# as their init, net-64.root and net-32.root with net.c, mem-64.root and
# mem-32.root with mem.c, other-64.root and other-32.root with other.c, and the
# ext2 volumes for run.sh. TREE is a built tree, for its musl and its KRFFS
# tools.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$1" && pwd)
mkdir -p "$2/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    for prog in call net mem other; do
        o=$2/r/$prog-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
            -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$prog.c" \
            "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
done
mkdir -p "$2/files"
yes "a line of the big file" | head -c 160M > "$2/files/big" # no holes, which need no cache
for disk in big second; do
    rm -f "$2/r/$disk.disk"
    truncate -s 256M "$2/r/$disk.disk"
done
"${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext2 -b 4096 -d "$2/files" -F "$2/r/big.disk"
"${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext2 -b 4096 -F "$2/r/second.disk"
rm -rf "$2/files"
