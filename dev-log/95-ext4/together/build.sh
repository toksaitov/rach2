#!/bin/sh
# build.sh TREE OUT: the roots OUT/r/all-64.root and all-32.root with all.c as
# their init and the programs of call-refused and ring-refused in /sbin, and
# the volumes for run.sh. TREE is a built tree, for its musl and its KRFFS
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
    list=$2/r/all-$bits.list
    "$cc" "-m$bits" -std=gnu11 -O2 -isystem "$m/include" -c -o "$2/r/beside-$bits.o" "$S/beside.c"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\n' > "$list"
    for src in together/all call-refused/call call-refused/net call-refused/mem \
        call-refused/other ring-refused/ring; do
        prog=${src#*/}
        o=$2/r/$prog-$bits.program
        stand= name=$prog
        case $prog in
        all) name=init ;;
        *) stand="-Dreboot=ended -Dmount=mounted $2/r/beside-$bits.o" ;;
        esac
        # shellcheck disable=SC2086
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
            -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" $stand "$S/../$src.c" \
            "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'file 0755 /sbin/%s %s\n' "$name" "$o" >> "$list"
    done
    root=$2/r/all-$bits.root
    rm -f "$root"
    truncate -s 6M "$root"
    "$T/build/krffs/mkfs.krffs" "$root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$list" "$root" > /dev/null
done
mke2fs=${MKE2FS:-/usr/sbin/mke2fs}
rm -rf "$2/files"
mkdir -p "$2/files" "$2/small"
yes "a line of the big file" | head -c 320M > "$2/files/big" # no holes, which need no cache
rm -f "$2/r/"*.disk
truncate -s 384M "$2/r/big.disk"
"$mke2fs" -q -t ext2 -b 4096 -d "$2/files" -F "$2/r/big.disk"
truncate -s 256M "$2/r/second.disk"
"$mke2fs" -q -t ext2 -b 4096 -F "$2/r/second.disk"
truncate -s 16M "$2/small/small.ext2"
"$mke2fs" -q -t ext2 -b 4096 -F "$2/small/small.ext2"
truncate -s 128M "$2/r/written.disk"
"$mke2fs" -q -t ext4 -b 4096 -d "$2/small" -F "$2/r/written.disk"
rm -rf "$2/files" "$2/small"
