#!/bin/sh
# run.sh OUT PROG TAG BITS WORDS: one guest with PROG, call, net, mem or other,
# as its init on the kernel OUT/k/TAG.BITS, after build.sh; WORDS go on the
# kernel's line, as c.load=none. It prints the program's lines and any panic, and leaves the
# console in OUT/r/PROG-TAG-BITS-LOAD.log. MEM is the memory in MiB, 128 unless
# set, and LIMIT the seconds the guest may take.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
load=${5#*c.load=}
o=$1/r/$2-$3-$4-${load%% *}
case $4 in
64) q=qemu-system-x86_64 ;;
*) q=qemu-system-i386 ;;
esac
for disk in big second; do
    cp --sparse=always "$1/r/$disk.disk" "$o.$disk"
done
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-70}" "$o.stopped" "$q" -nodefaults -accel kvm -cpu max \
    -smp 4 -m "${MEM:-128}" -kernel "$1/k/$3.$4" -append "$5" -initrd "$1/r/$2-$4.root" \
    -drive "file=$o.big,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$o.second,format=raw,if=virtio,cache=unsafe" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
    echo "run: $2 on $3, $4: qemu ended $?: $(tail -n 1 "$o.qemu")"
rm -f "$o.big" "$o.second"
echo "== $2 on $3, $4: $5"
tr -d '\r' < "$o.log" | grep -aE '^(NET|CALL|MEM|OTHER) |panic|BUG|lockdep:' || echo "run: no line of the program"
