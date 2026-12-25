#!/bin/sh
# guest.sh PROG TAG [KIND...]: PROG.c of this directory, or of PROGS, as the init
# of a guest on TAG's kernels of build.sh, all at once: 64, 32, mix, the i386
# program on the x86-64 kernel, and dep, the lock checker's, or the KINDs. Its lines, with a
# panic's and the lock checker's, are left in $W/r/PROG-TAG-KIND. The root is a
# KRFFS image, and /dev/disk0 an empty ext2 of 64 MiB. TREE is a built tree, for
# its musl and its KRFFS tools, and SRC the one whose tests ipc.c, uringt.c and
# fusering.c are, that of the kernel; WORDS, CPUS and LIMIT set the kernel's line, the
# processors and the seconds a guest may take, DEVICES more of QEMU's words, in
# which @O@ is the path of the guest's files, and
# BESIDE a program of Python that runs beside each guest with its QMP socket.
# SHARES=N gives each guest N directories by VIRTIOFSD, a virtiofsd, under the
# tags share0 and on, at 00:10.0 and on, whose `file` holds the tag. KEEP=1 leaves
# the disk of each guest, for its caller to look at and remove. A guest that
# passes LIMIT is read into $W/r/PROG-TAG-KIND.stopped before it is ended.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/last-reads}
P=${PROGS:-$S}
top=$(git -C "$S" rev-parse --show-toplevel)
R=${SRC:-$top}
T=${TREE:-$R}
MKE2FS=${MKE2FS:-/usr/sbin/mke2fs}
prog=$1 tag=$2
shift 2
mkdir -p "$W/r"

# compile BITS: the static program $W/r/PROG-BITS and its root image
compile() {
    case $1 in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$W/r/$prog-$1
    # shellcheck disable=SC2046
    $cc -m"$1" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -I "$R" -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$P/$prog.c" "$m/lib/libc.a" $($cc -m"$1" -print-libgcc-file-name) "$m/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root" && truncate -s 4M "$o.root" && "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
}

# run KIND: one guest
run() {
    bits=64 q=qemu-system-x86_64 k=64 o=$W/r/$prog-$tag-$1
    case $1 in
    32) bits=32 q=qemu-system-i386 k=32 ;;
    mix) bits=32 ;;
    dep) k=dep ;;
    esac
    rm -f "$o.disk" "$o.stopped" && truncate -s 64M "$o.disk" && "$MKE2FS" -q -t ext2 -b 4096 -F "$o.disk"
    qmp=
    [ -z "$BESIDE" ] || { qmp="-qmp unix:$o.qmp,server=on,wait=off"; python3 -I "$BESIDE" "$o.qmp" & }
    shares='' n=0
    while [ "$n" -lt "${SHARES:-0}" ]; do
        mkdir -p "$o.d$n" && echo "share$n" > "$o.d$n/file" && rm -f "$o.s$n"
        "$VIRTIOFSD" --shared-dir "$o.d$n" --socket-path "$o.s$n" --sandbox none --cache auto --log-level error \
            > "$o.v$n" 2>&1 &
        until [ -S "$o.s$n" ]; do kill -0 $! 2> /dev/null || return 1; done
        shares="$shares -chardev socket,id=s$n,path=$o.s$n -device vhost-user-fs-pci,chardev=s$n,tag=share$n,addr=0x1$n"
        n=$((n + 1))
    done
    [ -z "$shares" ] || shares="-object memory-backend-memfd,id=mem,size=${MEM:-512}M,share=on -machine memory-backend=mem $shares"
    # shellcheck disable=SC2086
    python3 "$top/tests/system/guest_limit.py" "${LIMIT:-80}" "$o.stopped" $q -nodefaults -accel kvm -cpu max -smp "${CPUS:-4}" -m "${MEM:-512}" \
        -kernel "$W/k/$tag$k" -append "$WORDS" -initrd "$W/r/$prog-$bits.root" \
        -drive "file=$o.disk,format=raw,if=virtio,cache=unsafe" $(printf %s "$DEVICES" | sed "s|@O@|$o|g") $shares $qmp \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
        echo "guest: $prog on $tag, $1: qemu ended $?: $(tail -n 1 "$o.qemu")"
    tr -d '\r' < "$o.log" | grep -aE "^($prog|site|row|races)|panic:|lockdep:|BUG" > "$o"
    rm -rf "$o.qmp" "$o".d[0-9] "$o".s[0-9]*
    [ -n "$KEEP" ] || rm -f "$o.disk"
}

compile 64 & a=$!
compile 32 & b=$!
wait $a && wait $b || exit 1
[ $# -gt 0 ] || set -- 64 32 mix dep
for k in "$@"; do run "$k" & done
wait
for k in "$@"; do
    echo "== $prog on $tag, $k: $(wc -l < "$W/r/$prog-$tag-$k") lines"
    [ -n "$QUIET" ] || cat "$W/r/$prog-$tag-$k"
done
