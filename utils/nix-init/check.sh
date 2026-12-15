#!/usr/bin/env sh
#
# check.sh: boot nix-init in QEMU as a NixOS root's first program, once with
# a made-up generation and once with each damaged input.
#
# Each case builds a disk whose one partition is an ext2 data partition, as
# the Lenovo's /data is, holding the root image /nixos/root.ext2, a store
# under /nix and the homes under /home, and boots the x86-64 kernel with
# `rach2.rootimage=MBRID=6e697869,1:/nixos/root.ext2`. The made-up
# generation's /init is a BusyBox script that prints its process id, its
# arguments and the mounts, then powers the machine off. The cases:
#
#   good          the record names the generation: it starts as process 1,
#                 with /run, /run/keys, /nix and /home mounted
#   norecord      no record
#   badrecord     a record cut short of its newline, as a torn write leaves it
#   nostore       no /nix/store on the data partition
#   nogeneration  the record names a store path that is not there
#   nomount       no /home on the data partition, so its bind fails
#   initrd        the generation was built for an initrd: it has prepare-root
#   nostart       the generation's /init names an interpreter that is not there
#
# A damaged case passes when the console has exactly one line of nix-init's
# other than its progress, the one the case expects, the generation does not
# start, and the machine restarts, which QEMU's -no-reboot turns into its
# exit. Each case prints `check: CASE: pass` or `check: CASE: fail: WHY`; the
# status is 0 when every case passed. A failed case's directory is kept as
# evidence and named; the rest is removed on every exit.
#
# Needs `make ARCH=x86_64 rach2 nix-init busybox` and `make
# build/tools/image/mkmbr`, and mke2fs and qemu-system-x86_64 on the host.
# RACH2_QEMU_ACCEL chooses kvm or tcg, tcg by default.
#
# Usage: sh utils/nix-init/check.sh [CASE ...]
#

set -u

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
KERNEL="$REPO/build/x86_64/rach2/kernel"
NIXINIT="$REPO/build/x86_64/nix-init/nix-init"
BUSYBOX="$REPO/build/x86_64/vendor/busybox/busybox"
MKMBR="$REPO/build/tools/image/mkmbr"
QEMU=${QEMU:-qemu-system-x86_64}
ACCEL=${RACH2_QEMU_ACCEL:-tcg}

# Seconds of console silence after which a boot counts as stuck: more than
# nix-init's pause before its restart.
SILENCE=60

# Two hashes of Nix's alphabet, the generation and BusyBox's own store path,
# and a third that names nothing.
GEN=/nix/store/0123456789abcdfghijklmnpqrsvwxyz-nixos-system-check-1
SHELLDIR=/nix/store/zyxwvsrqpnmlkjihgfdcba9876543210-busybox
MISSING=/nix/store/abcdfghijklmnpqrsvwxyz0123456789-nixos-system-check-2
RECORD=/etc/rach2/generation
ENOENT="No such file or directory"

# The features of the ext2 volumes this kernel's driver writes, as
# tools/image/mkext2.sh gives them.
PROFILE=sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal
PROFILE=$PROFILE,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize

work=
pid=
keep=
trap '[ -z "$pid" ] || { kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; }
      [ -z "$work" ] || [ -n "$keep" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

for f in "$KERNEL" "$NIXINIT" "$BUSYBOX" "$MKMBR"; do
    [ -x "$f" ] || { echo "check: $f: not built" >&2; exit 2; }
done
for t in mke2fs "$QEMU"; do
    command -v "$t" > /dev/null || { echo "check: $t: not found" >&2; exit 2; }
done

mkdir -p "${TMPDIR:-/tmp}"
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixinit.XXXXXX") || exit 2

# Write the made-up generation's /init into directory $1.
write_init() {
    cat > "$1/init" << EOF
#!$SHELLDIR/bin/sh
b=$SHELLDIR/bin/busybox
echo "gen-init: pid \$\$"
echo "gen-init: args" "\$0" "\$@"
\$b cat /proc/mounts | while read -r line; do echo "gen-init: mount \$line"; done
\$b ls /home | while read -r line; do echo "gen-init: home \$line"; done
echo "gen-init: done"
\$b poweroff -f
EOF
    chmod 755 "$1/init"
}

# Build case $1's disk in its directory: the root image and the data
# partition, each changed as the case asks.
build_disk() {
    d=$work/$1
    mkdir -p "$d/root/sbin" "$d/root/etc/rach2" "$d/root/data" \
        "$d/data/nixos" "$d$GEN" "$d$SHELLDIR/bin" "$d/data/home/alice" || return 1
    cp "$NIXINIT" "$d/root/sbin/init" || return 1
    case $1 in
        norecord) ;;
        badrecord) printf '%s' "$GEN" > "$d/root$RECORD" ;;
        nogeneration) printf '%s\n' "$MISSING" > "$d/root$RECORD" ;;
        *) printf '%s\n' "$GEN" > "$d/root$RECORD" ;;
    esac
    write_init "$d$GEN"
    [ "$1" != initrd ] || cp "$d$GEN/init" "$d$GEN/prepare-root" || return 1
    [ "$1" = nostart ] || cp "$BUSYBOX" "$d$SHELLDIR/bin/busybox" || return 1
    [ "$1" = nostart ] || ln -s busybox "$d$SHELLDIR/bin/sh" || return 1
    mv "$d/nix" "$d/data/nix" || return 1
    case $1 in
        nostore) rm -rf "$d/data/nix" ;;
        nomount) rm -rf "$d/data/home" ;;
    esac
    mke2fs -q -F -t ext2 -b 4096 -I 256 -O "$PROFILE" -E root_owner=0:0 -d "$d/root" \
        "$d/data/nixos/root.ext2" 8M > "$d/mke2fs.log" 2>&1 || return 1
    mke2fs -q -F -t ext2 -b 4096 -I 256 -O "$PROFILE" -E root_owner=0:0 -d "$d/data" \
        "$d/data.ext2" 32M >> "$d/mke2fs.log" 2>&1 || return 1
    rm -rf "$d/root" "$d/data"
    dd if=/dev/zero of="$d/disk" bs=1M count=0 seek=34 2> /dev/null || return 1
    "$MKMBR" --id 6e697869 "$d/disk" 1:32:83 > /dev/null || return 1
    dd if="$d/data.ext2" of="$d/disk" bs=1M seek=1 conv=notrunc 2> /dev/null || return 1
    rm -f "$d/data.ext2"
}

# Boot case $1's disk with its console in $work/$1/console, until QEMU exits
# or the console has been silent for SILENCE seconds. Returns 1 for a stuck
# boot, after stopping it.
boot() {
    log=$work/$1/console
    cpu=max
    [ "$ACCEL" = kvm ] && cpu=host
    : > "$log"
    "$QEMU" -nodefaults -no-reboot -display none -accel "$ACCEL" -cpu "$cpu" -m 512M \
        -kernel "$KERNEL" -append "rach2.rootimage=MBRID=6e697869,1:/nixos/root.ext2" \
        -drive "file=$work/$1/disk,format=raw,if=ide" -serial "file:$log" \
        2> "$work/$1/qemu.err" < /dev/null &
    pid=$!
    size=0 quiet=0
    while kill -0 "$pid" 2> /dev/null; do
        sleep 1
        now=$(wc -c < "$log")
        if [ "$now" -ne "$size" ]; then
            size=$now quiet=0
        else
            quiet=$((quiet + 1))
        fi
        if [ "$quiet" -ge "$SILENCE" ]; then
            kill "$pid" 2> /dev/null
            wait "$pid" 2> /dev/null
            pid=
            return 1
        fi
    done
    wait "$pid" 2> /dev/null
    pid=
    return 0
}

# Judge case $1 from its console; print the verdict and return 1 on a fail.
judge() {
    log=$work/$1/console
    tr -d '\r' < "$log" > "$log.txt"
    lines=$(grep '^nix-init: ' "$log.txt" | grep -v '^nix-init: starting ')
    count=$(printf '%s' "$lines" | grep -c '^nix-init: ')
    case $1 in
        good)
            for want in "gen-init: pid 1" "gen-init: args $GEN/init" "gen-init: done" \
                "nix-init: starting $GEN/init" "gen-init: home alice"; do
                grep -q -F -x "$want" "$log.txt" || { why="no line '$want'"; return 1; }
            done
            for at in /run /run/keys /nix /home; do
                grep -q "^gen-init: mount [^ ]* $at " "$log.txt" ||
                    { why="$at is not mounted"; return 1; }
            done
            [ "$count" -eq 0 ] || { why="nix-init said: $lines"; return 1; }
            return 0
            ;;
        norecord) want="no record: $RECORD: $ENOENT" ;;
        badrecord) want="bad record: $RECORD: no newline at its end" ;;
        nostore) want="no store: /data/nix/store: $ENOENT" ;;
        nogeneration) want="no generation: $MISSING: $ENOENT" ;;
        nomount) want="cannot mount: /data/home on /home: $ENOENT" ;;
        initrd) want="bad generation: $GEN: built for an initrd, so its init is systemd" ;;
        nostart) want="cannot start: $GEN/init: $ENOENT" ;;
        *) why="no such case"; return 1 ;;
    esac
    want="nix-init: $want; restarting"
    [ "$count" -eq 1 ] || { why="$count lines of nix-init's: $lines"; return 1; }
    [ "$lines" = "$want" ] || { why="it said: $lines"; return 1; }
    ! grep -q '^gen-init: ' "$log.txt" || { why="the generation started"; return 1; }
    return 0
}

status=0
[ $# -gt 0 ] || set -- good norecord badrecord nostore nogeneration nomount initrd nostart
for c in "$@"; do
    why=
    if ! build_disk "$c"; then
        why="the disk could not be built"
    elif ! boot "$c"; then
        why="the console was silent for $SILENCE s"
    elif judge "$c"; then
        echo "check: $c: pass"
        rm -rf "${work:?}/$c"
        continue
    fi
    echo "check: $c: fail: $why"
    status=1
    keep=1
done
[ -z "$keep" ] || echo "check: kept: $work"
exit "$status"
