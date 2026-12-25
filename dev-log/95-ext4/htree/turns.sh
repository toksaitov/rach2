#!/bin/sh
# turns.sh KERNEL GUEST PROGRAM [TURNS]: have Rach2 and Linux change the same
# directories in turn, and judge the volumes by e2fsck after each. KERNEL is
# Rach2's; GUEST the directory that tests/system/ext4/mklinux.sh made with
# PROGRAM, which is turns.c built by ../../94-big-lock/timers-graphics/build.sh.
# The volumes are files in TMPDIR, best on a tmpfs, and go at the end. The last
# of them is an ext2 one that Rach2 fills before it gets a journal. Ten turns,
# the default, take about a minute. A guest that has not ended after 60 s is
# read into TMPDIR/turns.PID.stopped.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/turns.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
make_volume() # NUMBER TYPE BLOCK HASH
{
    truncate -s 256M "$t/disk$1"
    mke2fs -q -t "$2" -b "$3" -N 20000 -E root_owner=0:0 -F "$t/disk$1" &&
        tune2fs -E hash_alg="$4" "$t/disk$1" >/dev/null || exit 1
}
make_volume 0 ext3 4096 half_md4
make_volume 1 ext3 1024 half_md4
make_volume 2 ext3 1024 tea
make_volume 3 ext3 1024 legacy
make_volume 4 ext3 2048 legacy
make_volume 5 ext2 4096 half_md4
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$3" >"$t/list"
truncate -s 4M "$t/image" && "$krffs/mkfs.krffs" "$t/image" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/image" >/dev/null || exit 1

guest() # KERNEL INITRD WORDS: run a turn, its console in $t/console
{
    set -- -kernel "$1" -initrd "$2" -append "console=ttyS0 $3"
    for i in 0 1 2 3 4 5; do
        set -- "$@" -drive "file=$t/disk$i,format=raw,if=virtio,cache=unsafe"
    done
    python3 "$top/tests/system/guest_limit.py" 60 "${TMPDIR:-/tmp}/turns.$$.stopped" \
        "${QEMU:-qemu-system-x86_64}" -nodefaults -accel kvm -cpu host -smp 4 -m 2G "$@" \
        -serial "file:$t/console" -display none -no-reboot </dev/null
}
bad=0
n=0
while [ "$n" -lt "${4:-10}" ]; do
    if [ $((n % 2)) = 0 ]; then
        who=Rach2
        guest "$1" "$t/image" ""
    else
        who=Linux
        guest "$2/vmlinuz" "$2/initrd" "quiet"
    fi
    n=$((n + 1))
    tr -d '\r' <"$t/console" | grep -a '^disk ' | sed "s/^/$who: /"
    if ! grep -aq '^turns: done' "$t/console" || grep -aq '^disk .*: [1-9][0-9]* faults\|mount: ' "$t/console" ||
        [ "$(grep -ac '^disk .* 0 faults' "$t/console")" != 6 ]; then
        echo "turns: turn $n by $who failed"
        tail -c 3000 "$t/console"
        bad=1
        break
    fi
    for i in 0 1 2 3 4 5; do
        e2fsck -fn "$t/disk$i" >"$t/said" 2>&1 || {
            echo "turns: disk $i after turn $n by $who: e2fsck:"
            head -20 "$t/said"
            bad=1
        }
    done
    if [ "$n" = 1 ]; then
        tune2fs -j "$t/disk5" >/dev/null || exit 1
    fi
done
[ "$bad" = 0 ] && echo "turns: result: $n turns, no fault"
[ -z "$KEEP" ] || cp "$t"/disk* "$t/console" "$KEEP"
exit "$bad"
