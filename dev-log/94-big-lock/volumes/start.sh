#!/bin/sh
# start.sh KERNEL..: a start of the installed system on each kernel of
# memory-files/build.sh in $W/k, side by side, with a login, then the mounts a
# user makes: an ext2 and a FAT32 image through a loop device, a tmpfs and a
# bind. Prints the holds of the big lock by the calls on mounts, for the start
# and for those mounts, and what the power off says of the volumes. TREE is a
# clone with build/nix/desktop.disk, which `make ARCH=x86_64 nix-desktop` makes
# and nothing here writes.
W=${W:-/tmp/volumes}
T=${TREE:?}

one() {
    d=$W/i/$1
    mkdir -p "$d"
    export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="$T/build/nix/desktop.disk"
    export RACH2_DESKTOP_KERNEL="$W/k/$1" RACH2_DESKTOP_MEMORY=4G
    r() { timeout 100 sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
    trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d"/desk/*.qcow2' EXIT
    trap 'exit 1' INT TERM HUP
    r start || return 1
    r login || echo "start: no login"
    r ssh "sh -s" <<'IN' 2>&1 | tr -d '\r'
c=/sys/kernel/debug/bkl/calls
[ -e $c ] || mount -t debugfs none /sys/kernel/debug
show() {
    awk -v w="$1" '$1 == "syscall" && ($2 == 165 || $2 == 166 || $2 == 167 || $2 == 155 || $2 >= 428 && $2 <= 433 || $2 == 442) {
            print "  call", $2, "calls", $3, "holds", $5; n += $3; m += $5 }
        $1 == "syscall" { h += $5 } END { print w ": mounts", n, "with", m, "holds; all calls", h }' $c
}
show start
cd /data && truncate -s 32M img vf && mkfs.ext2 -q -b 4096 img && mkfs.vfat -F 32 -s 1 vf > /dev/null && mkdir -p m
echo 0 > $c
mount -o loop img m && cp /etc/os-release m/a && mount -o remount,ro m && ! touch m/b 2> /dev/null &&
    mount -o remount,rw m && touch m/b && umount m && echo ext2 on a loop device: right
mount -o loop vf m && cp /etc/os-release m/a && umount m && mount -o loop,ro vf m &&
    cmp m/a /etc/os-release && umount m && echo FAT32 on a loop device: right
mount -t tmpfs t m && cp /etc/os-release m && umount m && echo tmpfs: right
mount --bind /etc m && cmp m/os-release /etc/os-release && umount m && echo bind: right
show "these mounts"
e2fsck -fn img | tail -n 1
fsck.vfat -n vf | tail -n 1
systemctl --failed --no-legend
dmesg | grep -i 'lockdep:\|panic\|page fault'
rm -rf img vf m
IN
    r stop && echo stopped
    grep -a 'shutdown:' "$d/desk/serial.log" | tail -n 4
}

mkdir -p "$W/i"
for k in "$@"; do
    (one "$k") > "$W/i/$k.out" 2>&1 &
done
wait
for k in "$@"; do
    echo "== $k"
    cat "$W/i/$k.out"
done
