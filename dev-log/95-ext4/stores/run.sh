#!/bin/sh
# run.sh KERNEL PROGRAM DISK [WORDS]: hold.c, built as PROGRAM by
# ../../94-big-lock/timers-graphics/build.sh, on one of our kernels, with a
# volume of TYPE, ext4 unless set, on an AHCI disk that DISK serves: slowdisk.c
# of ../../92-apps/queue-logins with head.patch. Each read takes 10 ms. With
# `way=N`, or `way=N hole`, in WORDS it takes 0.1 ms, and the disk refuses each
# block whose sectors begin with 0x50777. `over` puts an overlay over the
# volume. The races run for 20 s, a refused store for some seconds. The disk is
# a file in TMPDIR, which goes at the end.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
type=${TYPE:-ext4}
read_us=10000
case $4 in *way=*) read_us=100 ;; esac
t=$(mktemp -d "${TMPDIR:-/tmp}/stores.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 64M "$t/disk"
mke2fs -q -t "$type" -b 4096 -E root_owner=0:0 -F "$t/disk" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /data\ndir 0755 /m\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
REFUSE=50777 "$3" "$t/disk" "$t/socket" fifo $read_us 1000 50 1000 >/dev/null 2>"$t/refused" &
server=$!
while [ ! -S "$t/socket" ] && kill -0 $server; do sleep 0.05; done
python3 "$top/tests/system/guest_limit.py" 60 "$t/stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 256 -kernel "$1" \
    -initrd "$t/initrd" -append "console=ttyS0 fs=$type $4" \
    -drive "file=nbd:unix:$t/socket,format=raw,if=none,id=d,werror=report,rerror=report" \
    -device ahci,id=a -device ide-hd,drive=d,bus=a.0 -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
echo "stores: $type: $(wc -l <"$t/refused") writes refused"
tr -d '\r' <"$t/console" | grep -a '^hold:\|panic'
grep -aq '^hold: \(OK\|DONE\)' "$t/console"
