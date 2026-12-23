#!/bin/sh
#
# linux.sh: start the installed system once on NixOS's Linux kernel, with
# nothing written to its disks, and come back.
#
# Usage: linux.sh arm|restore      on Rach2
#        linux.sh check|leave      on Linux
#
# `arm` puts GRUB's modules on the boot partition and has the next start, and
# that one alone, load linux/bzImage and linux/initrd from the data partition
# with the words that linux.nix reads. The restart is left to the caller.
# `check` says what the disks have been asked to write since the start, which
# must be nothing, and what is mounted, and fails when a disk was written.
# `leave` does the same, then switches the machine off and has its clock start
# it 2 min later. `restore` puts the boot partition back as `arm` found it.
#
# linux/ holds, beside what linux.nix builds, bootpart.sh and p1runs.py of
# tools/lenovo/debian-ref and the modules linux.mod, ext2.mod and fshelp.mod of
# the pinned GRUB. START_DATA names the data partition, and START_GNU the GNU
# root's, or is empty for none, when they are not the LENOVO's. START_WORDS adds to Linux's line.
set -eu
cd "$(dirname "$0")"
data=${START_DATA:-/dev/disk0p6} gnu=${START_GNU-/dev/disk0p3}
DATA=$data
export DATA

# check: what Linux has done to the disks; 1 when one was written.
check()
{
    written=0
    for d in /sys/block/sd* /sys/block/vd* /sys/block/nvme*; do
        [ -e "$d/stat" ] || continue
        # Fields 5 and 7 are the writes and their sectors, 12 the discards.
        set -- $(cat "$d/stat")
        echo "linux: ${d##*/}: $1 reads of $3 sectors, $5 writes of $7 sectors, ${12:-0} discards, read-only $(cat "$d/ro")"
        [ "$5" = 0 ] && [ "$7" = 0 ] && [ "${12:-0}" = 0 ] || written=1
    done
    grep -E '^/dev/(sd|vd|nvme|loop)|^over-' /proc/mounts | cut -d ' ' -f 1-4 | cut -c 1-120
    echo "linux: swap: $(tail -n +2 /proc/swaps | wc -l) areas"
    for b in /sys/class/backlight/*/brightness; do
        [ ! -e "$b" ] || echo "linux: panel: $(cat "$b")"
    done
    echo "linux: sound cards: $(grep -c '^ *[0-9]' /proc/asound/cards 2> /dev/null || true)"
    echo "linux: failed units: $(systemctl --failed --no-legend --plain | awk '{ print $1 }' | tr '\n' ' ')"
    return $written
}

case ${1:-} in
arm)
    [ -e /dev/bootpart ] || { echo "linux: arm runs on Rach2" >&2; exit 1; }
    words=
    for word in $(cat /proc/cmdline); do
        case $word in rach2.rootimage=* | rach2.ifaddr=* | intel_iommu=*) words="$words $word" ;; esac
    done
    for unit in rach2-health.service tailscaled.service docker.service docker.socket containerd.service rdpd.service \
        systemd-timesyncd.service fstrim.timer logrotate.timer nix-gc.timer nix-optimise.timer; do
        words="$words systemd.mask=$unit"
    done
    here=$(blkid -o value -s UUID "$data")
    [ -z "$gnu" ] || words="$words start.gnu=$(blkid -o value -s UUID "$gnu")"
    top=$PWD
    [ "${top#/data/}" != "$top" ] || { echo "linux: $top is not on /data" >&2; exit 1; }
    cat > linux/boot.cfg <<X
# One start of NixOS's Linux on the installed system, for $top.
if [ "\${next_entry}" = "recovery" ]; then
    set next_entry=
    save_env next_entry
    insmod linux
    insmod ext2
    search --no-floppy --fs-uuid --set=root $here
    linux ${top#/data}/linux/bzImage$words start.data=$here systemd.swap=no systemd.restore_state=0 net.ifnames=0 modprobe.blacklist=ath9k,snd_hda_intel delayacct panic=10 ${START_WORDS:-}
    initrd ${top#/data}/linux/initrd
    boot
fi
X
    sync
    sh linux/bootpart.sh arm "$PWD/linux"
    ;;
restore)
    sh linux/bootpart.sh restore
    ;;
check)
    check
    ;;
leave)
    sh desk.sh down
    check || echo "linux: a disk was written" >&2
    echo 0 > /sys/class/rtc/rtc0/wakealarm
    echo +120 > /sys/class/rtc/rtc0/wakealarm
    systemctl poweroff
    ;;
*)
    sed -n 's/^# Usage: /usage: /p; s/^#        linux/       linux/p' "$0" >&2
    exit 2
    ;;
esac
