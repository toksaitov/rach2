#!/bin/sh
# nest.sh OUT TAG BITS LOW NAME WORDS: one guest with nest.c as its init on the
# kernel OUT/k/TAG.BITS, the outer image on a volume of the type LOW: ext4, vfat
# or tmpfs. WORDS go on the kernel's line, `n.time=40 n.none=5` for one, which
# needs a kernel with nest.patch. It prints what is wrong and the program's
# counts, and what e2fsck says of the three file systems afterwards; the console
# stays in OUT/r/nest-TAG-BITS-LOW-NAME.log. MEM is the memory in MiB, 192 unless
# set, CPUS the processors, 4 unless set, LIMIT the seconds the guest may take.
# With LOW `build` and a built tree as TAG it makes the roots and the volumes.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
R=$1/r
mke2fs=${MKE2FS:-/usr/sbin/mke2fs}
if [ "$4" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R/files"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        o=$R/nest-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -Wall -Wno-unused-result \
            -isystem "$m/include" -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" \
            "$S/nest.c" "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\n' > "$o.list"
        printf 'dir 0755 /%s\n' mnt m0 m1 m2 >> "$o.list"
        printf 'file 0755 /sbin/init %s\n' "$o" >> "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    rm -f "$R"/nest.*
    mkdir -p "$R/one"
    for type in ext2 ext4; do
        rm -f "$R"/files/* "$R"/one/*
        truncate -s 88M "$R/one/inner"
        "$mke2fs" -q -t $type -b 4096 -F "$R/one/inner"
        truncate -s 160M "$R/files/outer" "$R/files/outer.fat"
        "$mke2fs" -q -t $type -b 4096 -d "$R/one" -F "$R/files/outer"
        mkfs.vfat -F 32 "$R/files/outer.fat" > /dev/null
        mcopy -i "$R/files/outer.fat" "$R/one/inner" ::inner
        truncate -s 256M "$R/nest.$type"
        "$mke2fs" -q -t $type -b 4096 -d "$R/files" -F "$R/nest.$type"
    done
    truncate -s 256M "$R/nest.vfat"
    mkfs.vfat -F 32 "$R/nest.vfat" > /dev/null
    mcopy -i "$R/nest.vfat" "$R/files/outer" ::outer
    rm -f "$R"/files/*
    yes "a line of the big file" | head -c 200M > "$R/files/big" # no holes, which need no cache
    truncate -s 230M "$R/nest.big"
    "$mke2fs" -q -t ext2 -b 4096 -d "$R/files" -F "$R/nest.big"
    truncate -s 256M "$R/nest.swap"
    chmod 600 "$R/nest.swap"
    /usr/sbin/mkswap "$R/nest.swap" > /dev/null
    rm -rf "$R/files" "$R/one"
    exit
fi
o=$R/nest-$2-$3-$4-$5
case $3 in
64) q=qemu-system-x86_64 ;;
*) q=qemu-system-i386 ;;
esac
low=$4 outer=outer
case $6 in *n.fs=ext2*) fs=ext2 ;; *) fs=ext4 ;; esac
[ "$low" != tmpfs ] || low=$fs
case $6 in *n.outer=vfat*) outer=outer.fat ;; esac
trap 'rm -f "$o.disk" "$o.swap" "$o.outer" "$o.inner"' EXIT
cp --sparse=always "$R/nest.$low" "$o.disk"
cp --sparse=always "$R/nest.swap" "$o.swap"
began=$(date +%s) ended=0
# shellcheck disable=SC2086 # QARGS is words
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-150}" "$o.stopped" "$q" ${QARGS:-} -nodefaults -accel kvm \
    -cpu max -smp "${CPUS:-4}" -m "${MEM:-192}" -kernel "$1/k/$2.$3" \
    -append "rach2.framefail rach2.loglevel=6 n.low=$4 $6" -initrd "$R/nest-$3.root" \
    -drive "file=$R/nest.big,format=raw,if=virtio,cache=unsafe,readonly=on" \
    -drive "file=$o.disk,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$o.swap,format=raw,if=virtio,cache=unsafe" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || ended=$?
tr -d '\r' < "$o.log" > "$o.text"
{
    echo "== nest on $low as $4, $2, $3, $5, $(($(date +%s) - began)) s: $6"
    [ $ended -eq 0 ] || echo "qemu ended with $ended: $(tail -n 1 "$o.qemu")"
    grep -aE 'lockdep:|panic|BUG|was ended|INFO: task|short by|sync failed|oom.*(kill|end)|remounting|error' "$o.text" |
        head -n 40 || :
    grep -aE '^NEST' "$o.text" || echo "no line of the program"
    if [ "$low" != vfat ]; then
        /usr/sbin/e2fsck -fn "$o.disk" > "$o.fsck" 2>&1 && echo "e2fsck of the disk: clean" ||
            echo "e2fsck of the disk: $(tail -n 3 "$o.fsck")"
        debugfs -R "dump /$outer $o.outer" "$o.disk" 2> /dev/null
    else
        mcopy -n -i "$o.disk" ::outer "$o.outer"
    fi
    if [ $outer = outer ]; then
        /usr/sbin/e2fsck -fn "$o.outer" > "$o.fsck1" 2>&1 && echo "e2fsck of outer: clean" ||
            echo "e2fsck of outer: $(tail -n 3 "$o.fsck1")"
        debugfs -R "dump /inner $o.inner" "$o.outer" 2> /dev/null
    else
        /usr/sbin/fsck.vfat -n "$o.outer" > "$o.fsck1" 2>&1 && echo "fsck of outer: clean" ||
            echo "fsck of outer: $(tail -n 3 "$o.fsck1")"
        mcopy -n -i "$o.outer" ::inner "$o.inner"
    fi
    /usr/sbin/e2fsck -fn "$o.inner" > "$o.fsck2" 2>&1 && echo "e2fsck of inner: clean" ||
        echo "e2fsck of inner: $(tail -n 3 "$o.fsck2")"
} > "$o.said"
cat "$o.said"
