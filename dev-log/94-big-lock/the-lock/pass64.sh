#!/bin/sh
# pass64.sh TREE KERNEL W: the installed desktop of TREE's build/nix/desktop.disk on KERNEL, once: start, login,
# programs, file systems, KVM, logout, power off. W has the volumes of disks.sh in vols/ and tests/musl's three
# KVM programs in kvm/, and gets a picture of the desktop.
P=$(cd "$(dirname "$0")" && pwd); K=$(readlink -f "$2"); O=$(readlink -f "$3"); cd "$1" || exit 1
B=$(readlink -f build); W=$(mktemp -d "$O/pass64.XXXXXX")
for v in ext2 vfat exfat krffs; do cp --sparse=always $O/vols/$v $W/$v; d="$d -drive file=$W/$v,format=raw,if=virtio,cache=unsafe"; done
export RACH2_DESKTOP_DISK=$B/nix/desktop.disk RACH2_DESKTOP=$B/desktop RACH2_DESKTOP_KERNEL=$K RACH2_DESKTOP_DEVICES="$d" RACH2_DESKTOP_MEMORY=6G RACH2_DESKTOP_SOUND=none
R="sh tests/system/installed-desktop/run.sh"; trap '$R stop; rm -rf $W' EXIT
s=$(date +%s); at() { echo "[$(($(date +%s)-s)) s] $*"; }
$R reset >/dev/null 2>&1; $R start || { tail -40 $B/desktop/serial.log; exit 1; }; at started
$R ssh 'cat /proc/lockdep_stats; dmesg | grep -a lockdep | head -40'
$R login; at "login rc $?"
$R app xfce4-terminal -e 'sh -c "ls -lR /etc; top -b -n 1; sleep 3"'; $R app thunar /etc; $R app mousepad /etc/os-release; $R app xfce4-taskmanager; $R app firefox about:blank; sleep 4
$R app sh -c 'mpv --length=2 --vo=null av://lavfi:sine=440'; $R app xfce4-settings-manager; sleep 6; $R shot $O/desk.png; $R keys alt+f4; $R move 300 300; at "programs"
$R ssh 'ps -eo user,comm | grep ^test | sort | uniq -c | sort -rn | head -30; curl -sI http://10.0.2.2:1 ; ping -c 1 10.0.2.2 | tail -1; unshare -Urmpf --mount-proc true; echo "ns rc $?"; systemd-run -q --wait -p MemoryMax=64M dd if=/dev/zero of=/dev/null bs=1M count=50; echo "scope rc $?"; strace -f -o /dev/null true; echo "strace rc $?"; systemctl restart systemd-journald; nix-store --verify-path /run/current-system; echo "nix rc $?"'
for f in $P/fs.sh $O/kvm/*; do $R ssh "cat >/tmp/$(basename $f); chmod 755 /tmp/$(basename $f)" <$f; done
$R ssh 'ls /dev/disk*; DISKS="/dev/disk1 /dev/disk2 /dev/disk3 /dev/disk4" sh /tmp/fs.sh; dd if=/dev/zero of=/tmp/i bs=1M count=16 2>/dev/null; mkfs.ext2 -q -F /tmp/i; l=$(losetup -f --show /tmp/i); mkdir /tmp/lm; mount $l /tmp/lm && echo x >/tmp/lm/x; umount /tmp/lm; losetup -d $l; echo "loop rc $?"; for k in kvmmusl kvmipimusl kvmslotmusl; do timeout 60 /tmp/$k 2>&1 | tail -1; done'; at "file systems and KVM"
$R ssh 'loginctl list-sessions --no-legend; loginctl terminate-user test; sleep 3; systemctl is-active desktop-greeter; cat /proc/lockdep_stats; dmesg | grep -aE "lockdep|lockup|BUG|panic|stall|hung" | head -60'; at "logout"
$R stop; at "power off"; tail -5 $B/desktop/serial.log | cut -c1-200; grep -aE "lockdep:|panic|lockup" $B/desktop/serial.log | tail -20
