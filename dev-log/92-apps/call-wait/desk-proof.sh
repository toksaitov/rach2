#!/bin/sh
# desk-proof.sh KERNEL OUT [SECONDS]: task 6641's proof on the installed
# system in QEMU, as task 6634's dry run boots it: the x86_64 KERNEL on an
# overlay of build/nix/6641.disk, with 4 GiB of memory and a 4 GiB swap
# partition labelled swap, desk-loops.sh's loops as test beside memaccept's
# case 1, for SECONDS (600 unless given), and case 3, its records in OUT; the
# guest is powered off and its overlay removed on every exit path. Make the
# disk first, from the tree's root:
#
#   make ARCH=x86_64 krffs/test_authorized_keys nix-init
#   nix-build nix/system -A toplevel -o build/nix/6641 \
#       --arg modules "[ $PWD/nix/memory $PWD/nix/python $PWD/dev-log/92-apps/call-wait/guest.nix ]"
#   sh tests/system/systemd/mkdisk.sh build/x86_64/nix-init/nix-init \
#       "$(readlink -f build/nix/6641)" build/nix/6641.disk 16
set -u
[ $# -ge 2 ] || { echo "usage: desk-proof.sh KERNEL OUT [SECONDS]" >&2; exit 2; }
kernel=$1 seconds=${3:-600}
here=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$here/../../.." && pwd)
mkdir -p "$2/guest" && S=$(cd "$2" && pwd) || exit 1
key=$T/krffs/rach2_demo_ed25519
say() { echo "desk: $*"; }
desk()
{
    RACH2_DESKTOP=$S/guest RACH2_DESKTOP_DISK=$T/build/nix/6641.disk \
        RACH2_DESKTOP_KERNEL=$kernel RACH2_DESKTOP_MEMORY=4G \
        RACH2_DESKTOP_SOUND=none RACH2_DESKTOP_SEAT=none \
        RACH2_DESKTOP_DEVICES="-drive file=$S/swap.img,format=raw,if=virtio" \
        sh "$T/tests/system/installed-desktop/run.sh" "$@"
}
g() { ssh -i "$key" -p "$(cat "$S/guest/port")" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
end()
{
    [ ! -f "$S/guest/serial.log" ] || cp "$S/guest/serial.log" "$S/serial.log"
    desk stop >> "$S/desk.log" 2>&1
    rm -rf "$S/guest" "$S/swap.img"
}
trap end EXIT
trap 'exit 1' INT TERM
cd "$T" || exit 1
truncate -s 4098M "$S/swap.img"
printf 'label: gpt\nstart=2048, size=%d, type=swap\n' $((4096 * 2048)) | sfdisk -q "$S/swap.img" || exit 1
mkswap -q -L swap -o 1048576 "$S/swap.img" $((4096 * 1024)) || exit 1
desk start rach2.desktop=console > "$S/desk.log" 2>&1 || { say "the guest did not start"; exit 1; }
say "up on port $(cat "$S/guest/port"); swap: $(g 'swapon --show=NAME,SIZE --noheadings' | tr '\n' ' ')"
g 'cat > /var/tmp/forker.c' < "$here/forker.c"
g 'cat > /var/tmp/desk-loops.sh' < "$here/desk-loops.sh"
g 'sh /var/tmp/desk-loops.sh start' || { say "the loops did not start"; exit 1; }
sleep 5
say "loops started: rounds $(g 'cat /var/tmp/loops/1.n /var/tmp/loops/2.n /var/tmp/loops/3.n' | tr '\n' ' ')"
sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -c 1,3 -w "$seconds" -d /var/tmp -k "$key" \
    -p "$(cat "$S/guest/port")" -o "$S/accept" 127.0.0.1 > "$S/accept.log" 2>&1
say "accept status $?"
g 'sh /var/tmp/desk-loops.sh stop' > "$S/loops.txt" 2>&1
g 'journalctl -k -b --no-pager' > "$S/kernel.txt" 2>&1
say "done"
