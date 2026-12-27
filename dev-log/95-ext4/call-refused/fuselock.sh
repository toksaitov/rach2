#!/bin/sh
# fuselock.sh OUT TAG KIND WORDS: one guest with fuselock.c as its init on the
# kernels OUT/k/TAG.64 and TAG.32, KIND 64, 32, or mixed for both kinds of
# program on the x86-64 kernel. WORDS go on the kernel's line, `f.time=30
# rach2.framefail f.refuse` for one. It prints what is wrong, the reports of
# the lock checker first, and the program's counts; the console stays in
# OUT/r/fuselock-TAG-KIND-NAME.log, with NAME from the environment. MEM is the
# memory in MiB, 256 unless set, LIMIT the seconds the guest may take.
# With KIND `build` and a built tree as TAG it makes the roots and the disks.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
R=$1/r
mke2fs=${MKE2FS:-/usr/sbin/mke2fs}
if [ "$3" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R/files"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -Wall -Wno-unused-result \
            -isystem "$m/include" -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu \
            -Wl,-z,max-page-size=0x1000 -o "$R/fuselock-$bits" "$m/lib/crt1.o" "$m/lib/crti.o" \
            "$S/fuselock.c" "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    done
    for bits in 64 32; do
        o=$R/fuselock-$bits
        printf 'dir 0755 /sbin\ndir 1777 /tmp\n' > "$o.list"
        printf 'dir 0755 /%s\n' mnt a b c d la lb >> "$o.list"
        printf 'file 0755 /sbin/init %s\nfile 0755 /sbin/other %s\n' "$o" "$R/fuselock-32" >> "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    for type in ext2 ext4; do
        rm -f "$R/files/up.$type"
        truncate -s 24M "$R/files/up.$type"
        "$mke2fs" -q -t "$type" -b 4096 -F "$R/files/up.$type"
    done
    yes "a line of the big file" | head -c 200M > "$R/files/big" # no holes, which need no cache
    rm -f "$R/fuselock.disk"
    truncate -s 270M "$R/fuselock.disk"
    "$mke2fs" -q -t ext2 -b 4096 -d "$R/files" -F "$R/fuselock.disk"
    rm -rf "$R/files"
    exit
fi
o=$R/fuselock-$2-$3-${NAME:-run}
case $3 in
64) q=qemu-system-x86_64 kernel=64 root=64 mixed= ;;
mixed) q=qemu-system-x86_64 kernel=64 root=64 mixed=f.mixed ;;
*) q=qemu-system-i386 kernel=32 root=32 mixed= ;;
esac
trap 'rm -f "$o".disk?' EXIT
truncate -s 256M "$o.disk1"
/usr/sbin/mkswap "$o.disk1" > /dev/null 2>&1
truncate -s 8M "$o.disk2"
truncate -s 8M "$o.disk3"
truncate -s 56M "$o.disk4"
"$mke2fs" -q -t ext2 -b 4096 -F "$o.disk4"
set -- "$1" "$2" "$3" "$4" "-drive" "file=$R/fuselock.disk,format=raw,if=virtio,cache=unsafe,readonly=on"
for i in 1 2 3 4; do
    set -- "$@" -drive "file=$o.disk$i,format=raw,if=virtio,cache=unsafe"
done
words=$4 tag=$2 kind=$3 k=$1/k/$2.$kernel
shift 4
began=$(date +%s)
ended=0
# shellcheck disable=SC2086 # QARGS is words
timeout "${LIMIT:-240}" "$q" ${QARGS:-} -nodefaults -accel kvm -cpu max -smp "${CPUS:-4}" -m "${MEM:-256}" -kernel "$k" \
    -append "rach2.loglevel=4 $mixed $words" -initrd "$R/fuselock-$root.root" "$@" -debugcon "file:$o.inj" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || ended=$?
tr -d '\r' < "$o.log" > "$o.text"
echo "== fuselock on $tag, $kind, $(($(date +%s) - began)) s: $words"
[ $ended -eq 0 ] || echo "qemu ended with $ended: $(tail -n 1 "$o.qemu")"
grep -aE 'lockdep:|panic|BUG|hung|FUSELOCK BAD|was ended|oom_kill [1-9]' "$o.text" | head -n 60 || :
grep -aE '^FUSELOCK ' "$o.text" | grep -av BAD || echo "no line of the program"
for v in a b; do
    debugfs -R "dump /$v $o.$v" "$o.disk4" 2> /dev/null
    /usr/sbin/e2fsck -fn "$o.$v" > "$o.$v.fsck" 2>&1 && echo "e2fsck of /l$v: clean" ||
        echo "e2fsck of /l$v: $(tail -n 3 "$o.$v.fsck")"
    rm -f "$o.$v"
done
