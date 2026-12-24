#!/bin/sh
# movecut.sh PROGRAM KERNEL WORD [SECONDS]: boot movevol.c, built as PROGRAM by
# ../timers-graphics/build.sh, with the word refused, real or slow on one of our
# kernels, end the guest at its line "cut" or SECONDS after its line "ready",
# and say how many of its 4,000 files are on neither of the two disks, or with
# slow what the two have of the one large file. The disks are new ext2 volumes in
# TMPDIR, the second at 20 MB/s with slow.
[ $# -ge 3 ] || { echo "usage: movecut.sh PROGRAM KERNEL refused|real|slow [SECONDS]" >&2; exit 2; }
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/movecut.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
for d in disk two; do
    truncate -s 512M "$t/$d"
    mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -F "$t/$d" || exit 1
done
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$1" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
: >"$t/console"
slow=
[ "$3" = slow ] && slow=",throttling.bps-total=20000000"
qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 1024 -kernel "$2" -initrd "$t/initrd" \
    -append "console=ttyS0 quiet panic=-1 $3" -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$t/two,format=raw,if=virtio,cache=unsafe$slow" \
    -serial "file:$t/console" -display none -no-reboot </dev/null &
guest=$!
trap 'kill -9 $guest 2>/dev/null; rm -rf "$t"' EXIT
i=0
until grep -aq "^${4:+ready}${4:-cut}" "$t/console" || { [ -n "$4" ] && grep -aq '^ready' "$t/console"; }; do
    i=$((i + 1))
    [ $i -lt 900 ] && kill -0 $guest 2>/dev/null || { echo "movecut.sh: the guest did not end its moves" >&2; exit 1; }
    sleep 0.1
done
[ -z "$4" ] || sleep "$4"
kill -9 $guest
wait $guest 2>/dev/null
tr -d '\r' <"$t/console" | grep -a '^moved \|^umount\|^removal' | tail -n 3
# The names and sizes a directory of a disk has.
sizes() { debugfs -R "ls -l $2" "$t/$1" 2>/dev/null | awk 'NF >= 9 {print $NF, $6}'; }
if [ "$3" = slow ]; then
    echo "source: $(sizes disk / | grep '^big ')"
    echo "copy: $(sizes two / | grep '^big ')"
    exit
fi
# A file is there under its first name, or whole under the second volume's, or
# in the directory that volume covers, when it was not mounted at the copy.
{ sizes disk /s; sizes two / | grep ' 5000$'; sizes disk /two | grep ' 5000$'; } | awk '
    $1 ~ /^[0-9][0-9][0-9][0-9]$/ {there[$1] = 1}
    END {for (i = 0; i < 4000; i++) lost += !(sprintf("%04d", i) in there); print "files on neither disk: " lost + 0}'
