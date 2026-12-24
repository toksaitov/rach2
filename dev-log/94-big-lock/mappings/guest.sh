#!/bin/sh
# guest.sh build TAG [RACE on|off]: the kernels of TREE, x86-64 and i686, as TAG, with one
#     race of mutants.py put in for the build; TREE has nothing uncommitted
# guest.sh run PROG ARG DISK TAG: PROG of this directory in one guest for each architecture on
#     TAG's kernels, with ARG, and what it says. DISK is none, or TYPE:MIB for an empty
#     /dev/disk0 of ext2 or vfat
# The guests have 4 processors and MEM MiB, 512 unless it is set. The kernels, programs and
# consoles are in W. BUILT is a tree with everything built, for its musl and its KRFFS tools.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/mappings}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
B=${BUILT:-$T}
mkdir -p "$W/k" "$W/r"

# prog NAME BITS DIR: the static program, in DIR
prog() {
    case $2 in
    64) cc=x86_64-elf-gcc m=$B/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$B/vendor/musl/install ;;
    esac
    # shellcheck disable=SC2046
    $cc -m"$2" -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" -o "$3/$1" \
        "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$1.c" "$m/lib/libc.a" \
        $($cc -m"$2" -print-libgcc-file-name) "$m/lib/crtn.o"
}

# one PROG ARG DISK KERNEL BITS: one guest
one() {
    d=$W/r/$4-$1$5
    rm -rf "$d"
    mkdir -p "$d"
    prog "$1" "$5" "$d" && prog init "$5" "$d" || return 1
    printf %s "$2" > "$d/arg"
    cat > "$d/list" << END
dir 0755 /sbin
dir 0755 /mnt
dir 1777 /tmp
file 0755 /sbin/init $d/init
file 0755 /sbin/prog $d/$1
file 0644 /sbin/arg $d/arg
END
    truncate -s 4M "$d/root"
    "$B/build/krffs/mkfs.krffs" "$d/root" > /dev/null &&
        "$B/build/krffs/stageimage.krffs" "$d/list" "$d/root" > /dev/null || return 1
    truncate -s "${3#*:}M" "$d/disk" 2> /dev/null || truncate -s 1M "$d/disk"
    case $3 in
    ext2:*) mke2fs -q -t ext2 -b 4096 -F "$d/disk" ;;
    vfat:*) mkfs.vfat -F 32 "$d/disk" > /dev/null ;;
    esac
    gpu=
    [ "$1" = gem ] && gpu="-device edu"
    # shellcheck disable=SC2086
    timeout "${SECS:-120}" qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 \
        -m "${MEM:-512}" -kernel "$W/k/$4$5" -append "panic=1${gpu:+ rach2.i915fake}" -initrd "$d/root" $gpu \
        -drive "file=$d/disk,format=raw,if=virtio,cache=unsafe" -serial "file:$d/log" \
        -display none -no-reboot < /dev/null || echo "guest: $4: $1$5: qemu ended $?"
}

case $1 in
build)
    f='rach2/sys/mm/paging.c rach2/sys/mm/filemap.c rach2/sys/syscall_fs.c'
    if [ -n "$3" ]; then
        # shellcheck disable=SC2086
        git -C "$T" diff --quiet HEAD -- $f || { echo "guest: $T has changes" >&2; exit 1; }
        # shellcheck disable=SC2086
        trap 'git -C "$T" checkout -q HEAD -- $f' EXIT
        python3 "$S/mutants.py" "$T" "$3" "$4" || exit 1
    fi
    make -C "$T" ARCH=x86_64 rach2 > "$W/make64" 2>&1 &&
        cp "$T/build/x86_64/rach2/kernel" "$W/k/${2}64" &&
        make -C "$T" ARCH=i686 rach2 > "$W/make32" 2>&1 &&
        cp "$T/build/rach2/kernel" "$W/k/${2}32"
    ;;
run)
    one "$2" "$3" "$4" "$5" 64 & a=$!
    one "$2" "$3" "$4" "$5" 32 & b=$!
    wait $a
    wait $b
    for b in 64 32; do
        echo "== $5$b"
        tr -d '\r' < "$W/r/$5-$2$b/log" | grep -v '^<[4-7]>' | grep -v '^$'
    done
    ;;
*) sed -n '2,8s/^# //p' "$0" ;;
esac
